# Example 2 — NAND Technologies (SLC/TLC/QLC)

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

Three otherwise-identical devices, differing only in `Flash_Technology`
(SLC/TLC/QLC) and the per-pass NAND timing that technology implies, are
compared to see how differentiated per-pass read/program characteristics
propagate to observable device behavior — and where they don't.

## Experimental setup

Same geometry, `Overprovisioning_Ratio`, and request pattern across all
three technologies — only `Flash_Technology` and the timing table below
change. `Page_No_Per_Block` differs by one page (2048 SLC/QLC, 2049 TLC)
because MQSim requires it divisible by 3 for TLC. `One_Shot_Programming_
Enabled=false` throughout, so these numbers are never conflated with
Example 3's one-shot mechanism.

Three studies, same geometry: **read-only** (`Read_Percentage=100`),
**write-only** (`Read_Percentage=0`, `Device_Level_Data_Caching_Mode=
TURNED_OFF`), and an **optional cached mixed** illustration (50/50,
`WRITE_CACHE` config) — kept only to show how much a write-back cache
changes what a host actually experiences, not as a technology comparison
in its own right.

### Timing profile: source and provenance

Per-pass read/program latencies come from
[FEMU](https://femu-ose.github.io/manual/design/nand-timing/) (an
open-source NVMe SSD emulator, FAST '18). FEMU's own table is itself
source-attributed: MLC from a profile of real Micron L95B parts, TLC from
SimpleSSD, and **QLC explicitly scaled from TLC by FEMU's own authors, not
independently measured**. Block-erase latency is held equal across TLC
and QLC (FEMU's own value for both); SLC uses its own faster FEMU-sourced
value.

Mapping FEMU's page types onto MQSim's four latency fields requires one
check against the source (`src/nvm_chip/FlashMemory/FlashChip.h:113-130`,
`src/storage_subsystem/StorageSubsystemBuilder.cpp:70-103`): MQSim selects
*which* configured pass applies **by technology** —

| Field MQSim reads | SLC | TLC | QLC |
|---|---|---|---|
| `Page_Read_Latency_LSB` / `Page_Program_Latency_LSB` | used (only pass) | used | used |
| `..._CSB1` | configured, never read | used | used |
| `..._CSB2` | configured, never read | configured, never read | used |
| `..._MSB` | configured, never read | used | used |

so TLC's three real passes map onto FEMU's three TLC values (`LSB`,
`CSB1`, `MSB` — `CSB2` is set equal to `CSB1` for readability but MQSim
never reads it for TLC), and QLC's four real passes map 1:1 onto FEMU's
four QLC values. SLC's unused `CSB1`/`CSB2`/`MSB` fields are set equal to
`LSB` for the same reason.

| Field | SLC | TLC | QLC (scaled from TLC by FEMU) |
|---|---|---|---|
| Read LSB / CSB1 / CSB2 / MSB (ns) | 40,000 / — / — / — | 56,500 / 77,500 / — / 106,000 | 59,325 / 85,250 / 127,200 / 169,600 |
| Program LSB / CSB1 / CSB2 / MSB (ns) | 800,000 / — / — / — | 820,500 / 2,225,000 / — / 5,734,000 | 861,525 / 2,447,500 / 6,880,800 / 9,174,400 |
| Block erase (ns) | 2,000,000 | 3,000,000 | 3,000,000 |

**No real-hardware fidelity is claimed for MQSim's output.** The citation
above describes where the *input* timing values came from; it says
nothing about whether MQSim's simulated output matches a real device.

### Actual geometry and host-visible capacity

`Enabled_Preconditioning=true` (at 0% requested occupancy — a pure
reporting change, verified to leave IOPS and response time unaffected) is
turned on specifically to read back each technology's actual resolved
`Usable_Logical_Page_Capacity`, rather than asserting "same nominal
geometry" means "same capacity":

| Technology | `Page_No_Per_Block` | `Usable_Logical_Page_Capacity` (pages) |
|---|---:|---:|
| SLC | 2048 | 124,822,481 |
| TLC | 2049 | 124,883,433 |
| QLC | 2048 | 124,822,481 |

TLC's capacity is measurably larger (by exactly the one extra page per
block), not identical to SLC/QLC's.

## Results and technical interpretation

**Read-only** (`Device_Response_Time_Read`, µs):

| SLC | TLC | QLC |
|---:|---:|---:|
| 53.9 | 97.1 | 127.5 |

**Write-only** (`Device_Response_Time_Write`, µs):

| SLC | TLC | QLC |
|---:|---:|---:|
| 68.7 | 228.6 | 360.4 |

Every study serviced exactly as many requests as it generated, for all
three technologies.

![Latency by NAND technology](latency_by_technology.png)

The figure shows the read-only result only; write-only latency is
technology-sensitive (see above) but driven by a different mechanism —
buffer-admission backpressure, not per-pass NAND timing directly (see
below) — so it is reported in its own table rather than plotted alongside
the read-side, per-pass-timing-driven bars.

Read latency rises SLC → TLC → QLC, tracking the cited per-pass read-time
table directly — a 2.4× spread from SLC to QLC, consistent with the input
table's own read-side spread. This is the one latency comparison here
driven *directly* by per-pass NAND timing; the write-side difference is
driven by a different mechanism, covered next.

### Write-path mechanism: what acknowledges a write, and why write latency is now technology-sensitive

**Exactly which event acknowledges the host write**
(`DataCacheManagerFlashSimple.cpp`, the `Caching_Mode::TURNED_OFF`
write-request handler): the write's transactions are handed to finite
SRAM write-staging buffers (optionally DRAM-backed on overflow,
`docs/CONFIGURATION_REFERENCE.md`'s write-staging section), and the host
is acknowledged once the data finishes transferring into that buffer —
real, modeled transfer time, gated by a genuinely finite capacity that
can run out and apply backpressure. `handleTransactionServicedSignalFromPHY`
confirms the other half: once the NAND chip later finishes the actual
program operation, nothing further happens on the host side, since
completion was already signaled at staging-admission time.

**`Device_Level_Data_Caching_Mode`'s two supported modes
(`TURNED_OFF`/`WRITE_CACHE`, per `docs/CONFIGURATION_REFERENCE.md`) are
both early-acknowledgment paths, not an early-ack path and a
wait-for-NAND path**: `WRITE_CACHE` acks once data lands in the DRAM
write-cache (`writeToDestageBuffer`, timed by the DRAM access model);
`TURNED_OFF` acks once staging admission completes, with no DRAM
residency. Neither waits for the physical program to finish. This models
a power-loss-protected write buffer (real SSDs commonly acknowledge a
write once it is durably buffered, not once it is physically in flash).
It does mean that under either supported mode, `Device_Response_Time_
Write` never directly reflects NAND program latency — a modeling-scope
limitation, not a defect.

At this example's queue-depth-32, 2,000-request intensity, the write-
staging buffer fills enough, for the slower technologies specifically, to
make `Device_Response_Time_Write` technology-sensitive: a technology
whose NAND drains the buffer more slowly accumulates more backpressure
under the same sustained write arrival rate, and that backpressure *does*
reach host-visible ack timing, even though dispatch into staging is
itself unconditional and immediate, independent of NAND speed.

**This is not evidence that NAND programming performance is identical
across technologies.** `Average_Write_Transaction_Execution_Time` (the
physical NAND program execution duration, per transaction) shows a real,
monotonic, technology-ordered spread — 800 ns (SLC), 2,726 ns (TLC),
4,361 ns (QLC) — the statistic that directly isolates NAND program
execution duration at this workload scale. (Two other candidates were
checked and rejected: `Avg_Transaction_Waiting_Time` on
`User_Write_TR_Queue` measures queueing/dispatch contention, not NAND
execution duration, and `Fraction_of_Time_in_Execution` — a per-chip
busy-time fraction, real but undocumented in `docs/OUTPUT_REFERENCE.md`
— is not monotonic across technologies at this example's scale or at 20×
its volume, only becoming monotonic at a single isolated write per
technology, where the differences sit in the fourth decimal place.)
`Physical_Commands_Submitted_Write` and `Physical_Commands_Completed_
Write` both equal `Write_Request_Count` (2,000) exactly for all three
technologies — every physical program this run submitted also completed.

Four distinct quantities, not one, are what a "write latency" comparison
needs to keep separate for this workload:

| | SLC | TLC | QLC |
|---|---:|---:|---:|
| Host acknowledgment latency (`Device_Response_Time_Write`, µs) | 68.7 | 228.6 | 360.4 |
| Physical NAND program execution time (`Average_Write_Transaction_Execution_Time`, ns) | 800 | 2,726 | 4,361 |
| Active workload interval (`Workload_Window_Seconds`, s) | 0.017759 | 0.057568 | 0.090452 |
| Physical drain interval (`Lifetime_Seconds` − `Workload_Window_Seconds`, s) | 0.015475 | 0.059914 | 0.088231 |

The **active workload interval** is the sub-window the engine identifies
as "this flow was actually submitting and completing requests" (the same
field Example 4's IOPS/Little's-Law reconciliation uses). The **physical
drain interval** is everything in `Lifetime_Seconds` beyond that window —
trailing physical activity, dominated here by the same fixed ~5s
one-shot-buffer-expiration timeout present in every technology
(`docs/ONE_SHOT_EXPIRATION_LIFECYCLE.md`), which swamps the much smaller
technology-dependent remainder at this request count; it is reported for
completeness, not as a per-technology finding. **Host acknowledgment
latency and physical NAND program execution time move in the same
direction here (both rise SLC → TLC → QLC) but are not the same number
and do not have to move together in general** — the former is gated by
buffer admission and drain-rate backpressure, the latter is the chip's
own per-operation timing; this device's buffer-drain rate happens to be
a function of per-operation NAND timing, not because the simulator
collapses the two quantities into one.

## Reproduction instructions

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes its fresh output to `_regenerated/results.csv`
(gitignored, disposable), never to the committed `results.csv` above —
see [`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` explicitly to plot the run you just produced.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed=1`, identical across every run — this example's question is
  structural (technology, not randomness).
- `results.csv` columns are named `_us`/`_ns` to match the actual reported
  units (see `../EXPERIMENT_METHODOLOGY.md` §4).
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- These are FEMU's cited numbers, unmodified. QLC's values are explicitly
  disclosed by FEMU itself as scaled from TLC, not independently
  measured; this document does not claim otherwise.
- `Device_Response_Time_Write` never reflects NAND program latency
  directly under either supported caching mode — dispatch into staging
  is unconditional and immediate; its technology-sensitivity comes from
  buffer-admission backpressure, a different mechanism from NAND
  program-time measurement. `Average_Write_Transaction_Execution_Time`
  is the statistic that isolates NAND program execution duration
  directly at this workload scale.
- `SSDDevice.FlashChips`'s `Fraction_of_Time_in_Execution` field exists
  and is real, but is undocumented in `docs/OUTPUT_REFERENCE.md` and is
  unreliable for cross-technology comparison at every tested scale (see
  above).
- The optional cached-mixed study is illustrative only (one comparison
  point against the write-only, uncached figure); it is not a second
  independent technology comparison.

## References

- FEMU NAND timing model: <https://femu-ose.github.io/manual/design/nand-timing/>
  (FAST '18).
