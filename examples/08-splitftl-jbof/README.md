# Example 8 — Split-FTL/JBOF: Backend Scaling vs. DPU Compute Constraint

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

Does throughput scale with backend SSD count, and does a capacity-limited
DPU compute model stop that scaling at the same backend-count points
where an uncapped model keeps scaling? A JBOF (Split-FTL) enclosure is
scaled from 1 to 4 backend SSDs, with and without a DPU processing
constraint.

## Experimental setup

Matched comparison at `SSD_Device_Count` ∈ `{1, 4}`, with and without a
DPU processing constraint (`tests/nvme/common/base_ssdconfig.xml`/
`base_workload.xml` as the shared base, `StorageType=JBOF`, 4 channels ×
1 chip × 1 die × 2 planes, 128 blocks/plane, 512 pages/block;
`QUEUE_DEPTH`/`RANDOM_UNIFORM`, 100% read, `Average_Request_Size=32`,
`Average_No_of_Reqs_in_Queue=64`):

- **Uncapped**: `DPU_Core_Count` omitted (disabled), 4,000 requests.
- **DPU-capped**: `DPU_Core_Count=2`, `DPU_Processing_Time_Per_Fragment_ns=80000`,
  4,000 requests.

Both arms use the same request count, so request volume is not an
uncontrolled variable in the comparison.

## Results and technical interpretation

| Backends | DPU | Requests serviced | IOPS | `Fragments_Queued_For_Core` |
|---:|---|---:|---:|---:|
| 1 | Uncapped | 4000/4000 | 33,210 | 0 |
| 4 | Uncapped | 4000/4000 | 122,550 | 0 |
| 1 | Capped | 4000/4000 | 14,269 | 7,003 |
| 4 | Capped | 4000/4000 | 14,269 | 7,003 |

![Backend scaling](backend_scaling.png)

Uncapped, 1→4 backends gives a 3.69× IOPS increase (122,550 / 33,210) —
close to, not quite, the ideal 4×, consistent with a disclosed ~6 µs
backend-transport floor that exists independent of the DPU model and is
not eliminated by adding backends (`docs/FEATURES.md` §10).

Capped at a 2-core DPU budget, 1 and 4 backends produce the same IOPS
(14,268.838479, identical to six reported decimal places) — no scaling at
all. `Fragments_Queued_For_Core` is 0 in both uncapped runs and
identically 7,003 in both capped runs: the DPU's fixed 2-core compute
budget, not the backend count, is the binding constraint once capped —
adding backends adds flash parallelism the DPU has no spare capacity left
to dispatch work to.

## Reproduction instructions

```
$ python3 generate_configs.py   # only needed if you change the shared base files
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes to `_regenerated/results.csv` (gitignored),
never to the committed `results.csv` — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed` is the shared base fixture's own default, held fixed across all
  four runs — this example's question is structural (backend count, DPU
  constraint), not randomness.
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- This is a simulation-based scaling characterization, not a
  hardware-validation result. A separate real-enclosure comparison exists
  as private engineering work (`docs/FEATURES.md` §9), fixed at 1 DPU + 6
  backends; it does not sweep backend count or DPU core contention and is
  not included in this public distribution.
- The uncapped arm's own scaling is not purely "ideal parallelism minus
  zero": a DPU-core-count-independent backend-side serialization effect
  (~6 µs-scale, present even at 1 core) sits underneath this model
  (`docs/FEATURES.md` §10) and accounts for some of the uncapped arm's
  own sub-4× scaling — not all of the gap is DPU compute contention.
- `JBOF` and `SplitFTLSimple` are the same hardware under two display
  names (`tests/storage/test_jbof_splitftl_parity.py`); this example
  picks `JBOF`.
