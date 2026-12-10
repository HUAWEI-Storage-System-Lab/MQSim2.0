# Example 1 — Basic NVMe SSD: Queue-Depth Sweep

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and the seed/repeatability conventions every
example here follows.

## Research question and mechanism

How do throughput (IOPS) and latency respond as the number of outstanding
requests rises, and where does a single conventional NVMe SSD (QLC NAND,
page-level mapping) stop scaling? This is the baseline example for reading
any throughput/latency curve in this repository.

## Experimental setup

A single NVMe SSD, QLC NAND, page-level mapping — the repository's own
quickstart geometry. One synthetic flow, 100% random-uniform reads, fixed
8-sector request size. `Average_No_of_Reqs_in_Queue` (the synthetic
generator's closed-loop concurrency knob — "queue depth" in this example)
is swept across `{1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024}`.
`IO_Queue_Depth` (the controller's own hard ceiling) is fixed at `65535`,
comfortably above every swept value.

Request count scales with queue depth (`300 × queue depth`, clamped to
`[2000, 150000]`) so low queue depths still get enough samples and high
queue depths don't run unreasonably long — a run-time convenience, not
part of what's being measured.

Held constant across every run: geometry, `Flash_Technology=QLC`,
`Read_Percentage=100`, `Average_Request_Size`, `Seed=798`.

## Results and technical interpretation

| Queue depth | Requests serviced | IOPS | Device response time (µs) |
|---:|---:|---:|---:|
| 1 | 2000/2000 | 11,956 | 82 |
| 2 | 2000/2000 | 23,629 | 83 |
| 4 | 2000/2000 | 46,011 | 85 |
| 8 | 2400/2400 | 86,712 | 91 |
| 16 | 4800/4800 | 153,411 | 103 |
| 32 | 9600/9600 | 240,648 | 131 |
| 64 | 19200/19200 | 325,563 | 194 |
| 128 | 38400/38400 | 383,538 | 330 |
| 256 | 76800/76800 | 419,649 | 604 |
| 512 | 150000/150000 | 413,105 | 1,233 |
| 1024 | 150000/150000 | 413,103 | 2,462 |

Every row serviced exactly as many requests as it generated.

![Queue-depth sweep](queue_depth_sweep.png)

IOPS rises through queue depth 128, peaks around queue depth 256
(419,649), and is flat from 256 to 1024 (419,649 → 413,105 → 413,103 —
the last two differ by only 2, a real, deterministic consequence of this
fixed-seed simulation at these two queue depths, not statistical noise;
this simulator produces a byte-identical result for a repeated identical
run, so any reported difference reflects an actual difference in
simulated behavior, however small). Device response time keeps climbing
throughout, and roughly doubles with each doubling of queue depth past
256, while growing far more slowly before that point. Throughput flat
while latency keeps climbing is what device saturation looks like: once
every channel/plane is as busy as this geometry allows, additional
outstanding requests wait longer without finishing faster.

This is the result of one run at these exact values; a different geometry
or workload could plausibly saturate at a different queue depth or show a
less sharp knee. This example demonstrates the method for finding that
point for a given configuration, not a universal queue-depth number.

## Reproduction instructions

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes to `_regenerated/results.csv` (gitignored),
never to the committed `results.csv` — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed=798`, held fixed across every queue-depth point: this example's
  question is structural (concurrency), not about randomness.
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- Single flow, single stream — this does not address multi-stream fairness
  at a shared queue depth, or NVMe multi-queue-pair behavior (`tests/nvme`
  covers that separately).
- Request count scales with queue depth, so each point ran for a different
  simulated duration; IOPS and response time are both already-normalized
  (average) quantities, unaffected by run duration.
