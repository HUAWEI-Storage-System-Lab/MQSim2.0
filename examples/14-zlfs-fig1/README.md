# Example 14: Zone Count and NAND Parallelism (Z-LFS Figure 1 Analog)

## Research question and mechanism

This example is inspired by Figure 1 of *Z-LFS: A Zoned Namespace-tailored
Log-structured File System for Commodity Small-zone ZNS SSDs* (Hwang et
al., USENIX ATC 2025). It uses MQSim 2.0's ZNS support to ask the same
question that figure asks of a real device: as a workload spreads its
writes and reads across more zones at once, how much of a flash SSD's
internal parallelism does that actually reach, and where does the benefit
run out?

A Zoned Namespace (ZNS) SSD exposes its storage as a set of zones, each of
which must be written sequentially, like an append-only log. Internally,
the device still has the same physical structure as any other flash SSD:
several channels, each connecting to a number of dies, each die holding
many flash blocks. A single zone's own data lives in one physical slice
of that structure. If a workload only ever has one zone open at a time,
it can only ever keep that one slice of hardware busy. Opening more zones
at once changes this: different zones can land on different physical
channels and dies, and the device can genuinely work on several of them
in parallel.

This example measures that mechanism two ways: a **sequential-traversal
sweep** (one flow visits zones one at a time, filling each completely
before moving to the next — the main, published `results.csv`), and a
**genuine-concurrency diagnostic** (multiple independent flows, each
confined to its own zone, running at the same time — a controlled check
of what literal concurrent access produces, distinct from whatever
emergent overlap a single sequential flow's own write-acknowledgment
timing happens to produce). The two measure different things and the
distinction matters for this example's own headline result below:
**under the sequential sweep, only large-request writes and some reads
now show strong zone-count scaling; small-request writes plateau far
below the device's real parallelism ceiling. Under genuine concurrency,
every workload pattern tested reaches that ceiling.** This is explained
in detail in "Results and technical interpretation" below.

Z-LFS's own Figure 1 characterizes a real, commercial ZNS SSD this same
way: FIO issuing direct I/O to the raw block device, sweeping the number
of active zones from 1 to 256, at write sizes of 4 KiB, 128 KiB, and
2 MiB and read sizes of 4 KiB and 128 KiB, with 16 host threads and a
total queue depth of 32. A separate part of the paper (its own
conflict-probing analysis, not the Figure 1 experiment itself) infers
that the tested device has 16 channels and 128 dies, with zones assigned
to them round-robin — the same style of device-internal layout this
example's own simulated device uses, chosen deliberately to mirror that
inference rather than an arbitrary geometry. This example is not a
reproduction of that commercial device's measurements — it is a
simulation at a much smaller scale, built to exercise the same
underlying mechanism under MQSim's own, fully disclosed modeling
choices.

## Experimental setup

The simulated device has 16 channels, 8 dies per channel, and 2 planes
per die; its zones are striped across one die's own two planes, so the
device divides naturally into 128 independent physical groups (16
channels × 8 dies), each of which can hold a few zones' worth of data. At
the geometry used here, each zone holds 4 MiB (1,024 pages of 4 KiB
each), giving 384 zones in total — comfortably more than the 256 this
sweep tests. The device's write-staging buffer (`Data_Cache_Capacity`) is
1 MiB (256 pages).

The host side of the sequential sweep is a single, continuously running
workload flow with a fixed total of 32 requests allowed to be outstanding
at once (the paper's own "16 threads, queue depth 32," modeled here as a
single strict limit of 32 total outstanding requests — see "Modeling
assumptions and limitations"). That flow is told to touch N zones
starting from zone 0, for N = 1, 2, 4, ..., up to 256, visiting them in
address order, one filled to its own full capacity before the next
begins. Every configuration in this sweep therefore sends exactly one
zone's worth of data to each active zone: 1,024 requests of 4 KiB, 32 of
128 KiB, or 2 of 2 MiB, all equal to the same 4 MiB zone capacity, so the
*total* amount of data moved grows with the number of active zones within
each curve.

For the read workloads, every zone is pre-filled with valid data before
the timed run begins, so every read in the measured experiment is
reading real, previously written data; this initialization step is not
part of the timed measurement.

The genuine-concurrency diagnostic instead builds a workload of N
independent `IOFlowZNS` flows running in the same scenario, each confined
to its own single zone (`ZNS_Active_Zones=1`, a distinct
`ZNS_Starting_Zone_Id`), with each flow's own `Average_No_of_Reqs_in_Queue`
set to the fixed aggregate queue depth (32) divided evenly by N — so "N
concurrent zones" always means the same total of 32 outstanding requests,
spread across N zones, never N×32.
`diagnose_true_concurrency.py` verifies, from the simulator's own
output, that `Max_Concurrent_Active_Zones_Observed` equals N exactly for
every point before accepting any result.

## Results and technical interpretation

### The sequential-traversal sweep

![Throughput vs. number of concurrently-active zones, by request pattern](throughput_vs_zone_count.png)

| Zones active | WRITE 4 KiB | WRITE 128 KiB | WRITE 2 MiB | READ 4 KiB | READ 128 KiB |
|---:|---:|---:|---:|---:|---:|
| 1   | 39.6 MB/s | 39.7 MB/s | 39.6 MB/s | 177.5 MB/s | 177.7 MB/s |
| 16  | 74.2 MB/s | 77.3 MB/s | 596.3 MB/s | 182.5 MB/s | 473.5 MB/s |
| 256 | 78.5 MB/s | 80.2 MB/s | 597.0 MB/s | 182.8 MB/s | 513.6 MB/s |

**Only WRITE 2 MiB and READ 128 KiB show strong zone-count scaling here
(roughly 15x and 2.9x respectively); WRITE 4 KiB and WRITE 128 KiB
plateau at a far lower ceiling (~75–80 MB/s) than the device's real
parallelism allows, and READ 4 KiB stays essentially flat (177.5 → 182.8
MB/s, a 3% total change over a 256x zone-count increase).** This is not
simply "writes scale, reads don't" — neither statement holds uniformly
across request sizes, which is why no single, size-independent
read/write scaling claim is made here.

### Why WRITE 4 KiB/128 KiB plateau far below the channel ceiling

The genuine-concurrency diagnostic and the topology comparison below both
show the device's real multi-channel parallelism ceiling for 4 KiB writes
is still ~634 MB/s, not ~78 MB/s — so the sequential sweep's low WRITE
4 KiB/128 KiB plateau is not a parallelism limit of the device itself.

`SSDDevice.FlashChips`'s own `Fraction_of_Time_in_Execution`, reported
per chip (die-array execution time, not channel-bus occupancy — this
geometry's 1-chip-per-channel ratio means the per-chip and per-channel
counts coincide numerically here, though they remain different resources
in general), shows this directly for the sequential sweep's WRITE 4 KiB
and READ 4 KiB curves (`channel_utilization_diagnostic.csv`, generated by
`diagnose_concurrency.py`):

| Zones active | WRITE 4 KiB: frac. exec/chip | WRITE 4 KiB: lifetime (s) | READ 4 KiB: frac. exec/chip | READ 4 KiB: lifetime (s) |
|---:|---:|---:|---:|---:|
| 1  | 0.970 | 0.106 | 0.869 | 0.024 |
| 4  | 0.387 | 0.265 | 0.222 | 0.092 |
| 16 | 0.114 | 0.904 | 0.056 | 0.368 |
| 32 | 0.117 | 1.755 | 0.056 | 0.735 |

Both curves now decline toward a `1/N`-like pattern as zone count rises —
WRITE 4 KiB less steeply than READ 4 KiB (0.970 → 0.387 is a 2.5x drop for
a 4x zone-count increase, versus READ's 0.869 → 0.222, a 3.9x drop, close
to the full `1/N`), but neither stays flat the way WRITE 4 KiB did before
this device's write-staging admission became a genuine, enforced capacity
ceiling (`docs/CONFIGURATION_REFERENCE.md`'s write-staging section): a
single flow's own logical progress through the zone sweep can still run
some distance ahead of physical NAND completion (host writes are
acknowledged once data finishes transferring into the finite staging
buffer, not once the physical program completes), but a workload built
from many small (4 KiB/128 KiB), individually-admitted requests now
exhausts that lead far sooner than a workload built from few, large
(2 MiB) requests does. **The precise mechanism by which request
granularity changes how far the staging-admission path lets a single
flow's logical progress outrun physical drain is not traced to a specific
line of scheduling code here** — offered as the best-supported
explanation consistent with every measurement in this section, not a
confirmed root cause.

The topology comparison makes the same point from a different angle.
`topology_comparison.csv` (generated by `diagnose_concurrency.py`)
compares two device geometries with the same total die count (128) and
channel count (16) — **Topology A** (this example's own geometry: 16
channels × 1 chip/channel × 8 dies/chip) and **Topology B**
(`ssdconfig_topology_b.xml`: 16 channels × 8 chips/channel × 1 die/chip)
— under the sequential WRITE 4 KiB sweep:

| Topology | Zones active | Bandwidth | Chip slots engaged / available per channel |
|---|---:|---:|---:|
| A (8 dies/chip) | 32 | 76.5 MB/s | 1 / 1 |
| A (8 dies/chip) | 64 | 77.6 MB/s | 1 / 1 |
| B (8 chips/channel) | 32 | 76.5 MB/s | 2 / 8 |
| B (8 chips/channel) | 64 | 77.6 MB/s | 4 / 8 |

**Topology A and B now report identical bandwidth at matching zone
counts under this sweep** — topology B's extra chip-slot parallelism
makes no measurable difference here, unlike the device's real behavior
(see "Genuine concurrent zone access" below, where the same topology
comparison, run under literal concurrent flows instead of the sequential
mechanism, does show topology B reaching roughly double topology A's
throughput). This is further evidence that something common to both
topologies — not channel or chip-slot parallelism, which differs between
them — is now the binding constraint for the sequential WRITE 4 KiB
sweep specifically.

### The actual host-acknowledgment mechanism

A write is acknowledged to the host once its data finishes transferring
into the device's finite write-staging buffer, not once the physical NAND
program operation that will store it has actually finished (this is the
same mechanism Example 2 documents in detail). That lets a single flow's
own logical progress through the zone sweep run ahead of the physical
backlog still draining behind it, for however long the staging buffer's
own admission policy allows — which, as shown above, now depends on
request granularity in a way it previously did not. A read has no
equivalent shortcut: a read is only complete once its data has actually
come back from NAND, so the host's logical progress can never get ahead
of physical completion for reads, and the strict 32-outstanding-request
limit caps how many physical reads can ever be in flight — in this
single-flow streaming generator, effectively the one zone the host's
logical pointer currently sits in. This still correctly explains why
READ 4 KiB stays flat; it does not, by itself, explain why READ 128 KiB
now rises substantially under the same sequential mechanism (see
"Modeling assumptions and limitations").

The throughput number reported throughout this example is always total
bytes moved divided by the full length of the simulated run
(`Lifetime_Seconds`), including however long it took the last physical
NAND operation to finish after the host's own request stream ended — it
is not a measurement of how fast the host could *submit* requests, and
cannot be inflated by early acknowledgment.

### Genuine concurrent zone access

Everything above measures the sequential sweep's single-flow,
zone-at-a-time traversal. `gen_workload_concurrent.py`/
`diagnose_true_concurrency.py` instead drive literal concurrent access —
N independent `IOFlowZNS` flows, each confined to its own zone, running
at the same time:

| Zones concurrently active | WRITE 4 KiB (aggregate) | READ 4 KiB (aggregate) |
|---:|---:|---:|
| 1  |    39.6 MB/s |   177.5 MB/s |
| 4  |   158.5 MB/s |   709.9 MB/s |
| 8  |   317.0 MB/s | 1,419.7 MB/s |
| 16 |   634.1 MB/s | 1,528.5 MB/s |
| 32 |   629.4 MB/s | 1,528.6 MB/s |

![Genuine concurrent zone access: writes scale linearly to 16 channels; reads rise but fall short](concurrent_zone_scaling.png)

**Under genuine concurrency, WRITE 4 KiB reaches its full channel-ceiling
throughput (634.1 MB/s at 16 zones) — the ~78 MB/s plateau above is
specific to the sequential single-flow mechanism, not a parallelism limit
of the device.** Writes scale almost exactly linearly with zone count up
to 16 (this device's channel count): 1.00x, 4.00x, 8.00x, 16.00x at
1/4/8/16 zones. Reads scale linearly through 8 zones (1.00x, 4.00x,
8.00x) and saturate at 8.61x by 16 zones — below the full 16x writes
reach, consistent with reads' five-times-faster per-page physical
latency (`Page_Read_Latency_LSB=40,000` ns vs.
`Page_Program_Latency_LSB=200,000` ns) letting fewer concurrently active
zones already keep every channel continuously busy. Both patterns flatten
once zone count exceeds the channel count (32 zones: writes 629.4 vs.
634.1 MB/s at 16, essentially no further gain; reads 1,528.6 vs. 1,528.5
MB/s, identical within measurement noise). Saturated aggregate read
throughput (1,528.5 MB/s) is higher than saturated aggregate write
throughput (634.1 MB/s) once both are fully parallelized — the ratio
(1,528.5 / 634.1 ≈ 2.41) sits below the full 5x NAND-timing asymmetry
for the same reason as before: other fixed per-request overheads this
device model also charges.

**Topology A vs. B, under genuine concurrency, confirms the topology
advantage the sequential sweep no longer shows**: at 32 concurrently
active zones, topology B (8 chips/channel) reaches 1,213.9 MB/s while
topology A (8 dies/chip) reaches 629.4 MB/s — topology B very close to
double topology A's throughput, matching the earlier topology-comparison
finding and confirming it is not an artifact of the sequential-traversal
method specifically.

**The sequential-traversal experiment (the main sweep, `results.csv`) is
retained, not discarded.** Early write acknowledgment is a property of
this device's host interface, not of either workload-generation
mechanism, so it still applies to each of the N concurrent flows' own
writes too. What the sequential mechanism demonstrates that the
concurrent-flow one does not is different: whether genuine multi-zone
overlap can emerge from a *single* flow's own early-acknowledgment
backlog spilling across a zone boundary, with no explicit concurrency
requested at all. The concurrent-flow mechanism answers a different,
complementary question: what happens when multiple zones are explicitly,
verifiably accessed at once, with a controlled, fixed aggregate queue
depth. The two experiments measure genuinely different things and are
both kept, each clearly labeled for which it is — and, as this section
shows, they can now disagree substantially for small-request-size writes
specifically, which is itself the most useful thing the comparison
reveals.

## Reproduction instructions

Build MQSim from the repository root, then run everything from this
directory (or pass this directory's files with their full path).

```
$ make                                          # from the repository root
$ ./run_experiment.sh /path/to/MQSim smoke      # quick check: 2 workloads x 3 zone counts
$ ./run_experiment.sh /path/to/MQSim full       # full sweep: 5 patterns x 9 zone counts = 45 runs
$ python3 plot_results.py _regenerated/results_full.csv
$ python3 diagnose_concurrency.py /path/to/MQSim            # chip execution-time + topology A/B
$ python3 diagnose_true_concurrency.py /path/to/MQSim       # genuine concurrent zone access
$ python3 plot_concurrent.py _regenerated/concurrent_zone_diagnostic.csv
```

`run_experiment.sh smoke` writes `_regenerated/results_smoke.csv` (6
rows); `full` writes `_regenerated/results_full.csv` (45 rows, ~45
minutes total, dominated by the three 256-zone write configurations at
roughly 10–11 minutes each) — a completely separate dataset from the
smoke matrix. All scripts write only to `_regenerated/` (gitignored,
disposable), never to the committed files above — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
Each plotting script with no argument replots its committed reference;
pass the `_regenerated/` path to plot your own run.
`diagnose_concurrency.py`/`diagnose_true_concurrency.py` validate every
run's own ZNS-violation counters and result-document well-formedness
(and, for the latter, that `Max_Concurrent_Active_Zones_Observed` equals
the configured zone count exactly) before writing any output.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- One seed per configuration: this workload family's address pattern and
  request sizes are fully determined once zone count and request size are
  chosen — a different random seed produces an identical result.
- This is a simulation study. No physical storage device was measured.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) and
[`../06-zns/`](../06-zns/) for the general run/read/units conventions and
baseline ZNS configuration conventions this example builds on.

## Modeling assumptions and limitations

- **Scale.** This example's simulated device is a small, synthetic
  geometry (384 zones, 4 MiB each); the paper's own device is a commodity
  multi-terabyte ZNS SSD. Nothing here should be read as matching the
  paper's own absolute throughput numbers — only the qualitative
  mechanism (zone-to-physical-resource assignment enabling parallelism)
  is compared.
- **No host-thread model.** MQSim has no concept of separate host
  threads; this example models the paper's "16 threads, queue depth 32"
  as a single flow with a strict limit of 32 total outstanding requests.
  The paper itself does not state whether its own 32 is a total across
  all 16 threads or 32 per thread, so this example's choice is a
  disclosed interpretation, not a value taken directly from the paper.
- **The zone-count-vs-volume relationship is a mechanism constraint, not
  a free choice.** This workload generator fills one zone to its own
  full capacity before moving to the next; every configuration here
  therefore sends exactly one zone's worth of data to each active zone,
  so total data moved grows with zone count within each curve.
- **The READ 128 KiB sequential-sweep rise (177.7 → 513.6 MB/s) is not
  explained by the write-acknowledgment mechanism above, since reads have
  no equivalent early-ack shortcut.** It is reported as measured, without
  an invented explanation; it was not present in an earlier version of
  this measurement (which showed READ 128 KiB nearly flat, 177.7 → 189.1
  MB/s), and the specific accumulated production fix responsible — among
  the several made since that measurement (write-staging admission,
  deterministic TSU/Engine initialization order, the RNG endpoint-rarity
  fix, one-shot density-mode gating) — has not been isolated.
- **No modeled write-buffer backpressure limit beyond the finite staging
  capacity itself.** Across the bounded workloads this example actually
  runs, the gap between acknowledged and physically completed writes is
  observed to stay bounded — but this is an empirical observation of
  these specific, finite workloads, not a structural guarantee.
- **Why WRITE 4 KiB/128 KiB plateau far below the device's real
  parallelism ceiling under the sequential sweep is explained mechanistically
  (write-staging admission interacting with request granularity) but not
  traced to a specific line of scheduling code** — see "Why WRITE 4
  KiB/128 KiB plateau" above.
- **The genuine-concurrent-flow diagnostic covers two request patterns
  (`write_4k`, `read_4k`) at five zone counts (1, 4, 8, 16, 32) for
  topology A, and `write_4k` only at two zone counts (16, 32) for
  topology B** — a deliberately bounded diagnostic, not a second full
  45-point campaign.
- **The topology A/B comparison (both the sequential-sweep and the
  genuine-concurrent-flow versions) covers one request pattern
  (`write_4k`) only.**
- **One seed per configuration is a complete measurement here**, not an
  abbreviated one: this workload family's address pattern and request
  sizes are fully determined once zone count and request size are
  chosen, so a different seed reproduces an identical result.
- This is a simulation study. No physical storage device was measured.

## References

Hwang, et al. "Z-LFS: A Zoned Namespace-tailored Log-structured File
System for Commodity Small-zone ZNS SSDs." *Proceedings of the 2025
USENIX Annual Technical Conference (ATC '25)*.
<https://www.usenix.org/system/files/atc25-hwang.pdf>. See the paper's
Figure 1 and Section 3 for the original, commercial-hardware experiment
this example is inspired by.
