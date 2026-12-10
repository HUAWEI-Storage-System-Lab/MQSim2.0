# Example 7 — ONFI SCA vs. Conventional

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

Under what channel/LUN geometry does ONFI 6.0's Smart Command Addressing
(SCA) — which lets multiple LUNs on the same channel share the DQ bus at
command granularity — reduce latency over Conventional addressing, and
under what geometry does it provide none?

## Experimental setup

2 geometries × 2 addressing modes = **4 device configurations**
(`ssdconfig_{1lun,4lun}_{conventional,sca}.xml`), each run at 2 workload
intensities (queue depth 1 and 32) = **8 executions**:

- **Geometry**: 4 LUNs/channel (`Chip_No_Per_Channel=2`, `Die_No_Per_
  Chip=2` — the geometry `tests/storage/test_sca_dispatch.py` documents as
  the minimum that can exhibit cross-LUN contention at all) vs. 1
  LUN/channel (`Chip_No_Per_Channel=1`, `Die_No_Per_Chip=1` — no sibling
  LUN on the same channel to share a DQ bus with).
- **Mode**: `ONFI_Protocol_Mode=CONVENTIONAL` vs. `SCA`, both
  `ONFI_Revision=ONFI_6_0`, `ONFI_Timing_Mode=21` — the only field that
  differs between the two config files in each geometry pair.
- **Intensity**: `Average_No_of_Reqs_in_Queue` (queue depth, the same knob
  Example 1 uses) at `1` and `32`.

Held constant throughout: `Flash_Channel_Count=16`, `IO_Queue_Depth`,
`Queue_Fetch_Size`, workload shape (50% read, random-uniform, fixed
request size), `Seed=1`.

## Results and technical interpretation

| Geometry | Mode | Queue depth | `Device_Response_Time` (µs) |
|---|---|---:|---:|
| 4 LUNs/channel | Conventional | 1 | 37 |
| 4 LUNs/channel | SCA | 1 | 37 |
| 4 LUNs/channel | Conventional | 32 | 55 |
| 4 LUNs/channel | SCA | 32 | 55 |
| 1 LUN/channel | Conventional | 1 | 37 |
| 1 LUN/channel | SCA | 1 | 37 |
| 1 LUN/channel | Conventional | 32 | 72 |
| 1 LUN/channel | SCA | 32 | 72 |

Every one of the 8 runs serviced 2000/2000 requests cleanly, with no
simulator warnings.

![ONFI SCA vs. Conventional](onfi_comparison.png)

### SCA shows no measurable benefit at this configuration's precision

**SCA and Conventional report the identical whole-microsecond
`Device_Response_Time` value at every one of the four geometry/intensity
combinations**, including the one chosen to favor SCA (4 LUNs/channel,
high queue depth).

**This is not a claim that the two runs' output documents are
byte-for-byte identical — they are not.** `Device_Response_Time` is
reported from `IOFlowBase::GetDeviceResponseTime()`, declared `uint32_t`
(whole microseconds) in `src/host/IOFlows/IOFlowBase.h` — the field
itself truncates to an integer before it is ever written out. Diffing the
two full result documents for the 4-LUN/QD32 pair directly: 262 lines
differ, including `Lifetime_Seconds` (0.003654 vs. 0.003647 s), `IOPS`
(547,369.94 vs. 548,376.54), and `Bandwidth` — every continuous-valued
statistic shows the two runs are genuinely different simulations. What
the evidence supports is narrower: at this geometry and intensity, the
two modes' device response times agree to the nearest whole
microsecond — the only precision this coarsely-rounded field can
distinguish.

The two configs in each geometry pair differ in exactly one field
(`ONFI_Protocol_Mode`), so this isn't a config mistake. Looking at the
per-queue `Avg_Transaction_Waiting_Time` statistics from the 4-LUN/QD32
run — the condition most likely to produce cross-LUN contention — 384 of
the reported queue instances show a waiting time of exactly `0`, and only
a handful show any wait at all, small (10–26 ns). SCA's mechanism is
sharing one channel's DQ bus between commands on different LUNs that are
genuinely in flight at the same time; with `Flash_Channel_Count=16` and
only 2000 requests spread across all of them even at queue depth 32, each
channel sees on the order of 2 outstanding commands on average — too thin
for the multi-LUN overlap SCA exploits to occur often enough to move the
reported average at all.

**This example does not conclude SCA has no benefit in general** — only
that it showed none in this specific, deliberately-controlled
configuration.

### A targeted follow-up diagnostic: concentrating contention onto one channel

To check whether the 16-channel spread was really the limiting factor, a
diagnostic concentrates the same QD-32 workload onto a single channel
(`Channel_IDs=0` only, 4-LUN geometry) — maximizing same-channel,
cross-LUN simultaneous dispatch rather than spreading it thin — at 2
seeds and both addressing modes (4 runs, each independently generated and
serviced 2,000/2,000 requests cleanly). `run_single_channel_diagnostic.sh`
reproduces this directly.

The whole-microsecond `Device_Response_Time` field is too coarse, on its
own, to reliably characterize an effect this small.
`extract_channel0_wait.py` addresses this directly: the simulator's
device-wide `Average_Write/Read_Transaction_Waiting_Time` fields average
over all 16 channels' queues, 15 of which are completely idle in this
single-channel workload, diluting any real channel-0 contention to
near-zero (`avg_write_transaction_waiting_time_ns=0` in every one of
these four runs). Each per-queue element carries its own
channel/chip/priority identity in its own `Name` attribute (e.g.
`User_Read_TR_Queue@0@1@HIGH`), not in the XML tag, so the script keeps
only channel 0's own queues (both LUNs, both directions, every priority)
and reports their dequeued-transaction-weighted average wait time:

| Seed | Mode | `Device_Response_Time` (µs) | Channel-0 weighted avg. waiting time (ns) | Transactions counted |
|---:|---|---:|---:|---:|
| 1 | Conventional | 326 | 591.73 | 972 |
| 1 | SCA | 322 | 584.99 | 972 |
| 42 | Conventional | 416 | 745.70 | 1,012 |
| 42 | SCA | 415 | 742.42 | 1,012 |

Concentrating onto one channel **does** produce a measurable difference
(unlike the 16-channel spread, where the two modes matched exactly at
whole-microsecond precision) — confirming the 16-channel null result
really was a contention-density effect, not a sign that this
implementation never differs. At channel-0-specific, nanosecond-precision
level, **SCA shows a small, consistently lower weighted waiting time than
Conventional at both seeds** (584.99 vs. 591.73 ns, −1.1%; 742.42 vs.
745.70 ns, −0.4%).

**This is reported as this run's own result at two tested seeds, not a
general "SCA wins" conclusion**: the effect is small (≤1.1%), measured at
only two seeds, and no additional seeds were run to strengthen the
direction — doing so would be exactly the kind of repeated seed/config
tuning toward a favorable headline this investigation avoids. A plausible
mechanism for the small size: SCA's own CA-phase accounting adds a real,
explicit per-fresh-selection cost (`scheduleCAPhase`'s `t_CELCLK`
turnaround, `src/ssd/NVMPHYONFINVDDR2.cpp`) that Conventional's simpler,
atomic combined command+data event does not pay at all — so SCA's
cross-LUN DQ-sharing benefit has its own overhead to overcome first, and
at this contention level the two are close, with SCA's own benefit
slightly ahead by this more precise measure.

**Conclusion for this example's research question**: the null result at
16 channels reflects insufficient cross-LUN contention density, not a
defect in dispatch correctness (no forbidden error signature, no hang, in
any of the 12 runs across both experiments — 8 from the main sweep's 4
configurations at 2 intensities each, plus 4 from the single-channel
diagnostic's 2 seeds at 2 modes each — 12 total executions, not 12
distinct configurations) and not an absence of any modeled difference
between the two modes. Whether the implemented SCA semantics produce a
reliably-signed net benefit beyond these two seeds, or at some other, more
extreme configuration, remains an open question this investigation does
not resolve.

## Reproduction instructions

```
$ python3 generate_configs.py   # only needed if you change the base files
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
$ ./run_single_channel_diagnostic.sh /path/to/MQSim   # the 4-run follow-up above
```

Both scripts write their fresh output to `_regenerated/` (gitignored,
disposable) — `results.csv` and `single_channel_diagnostic.csv`
respectively, never the committed files above — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed=1`, identical across all 8 main-sweep executions — this example's
  question is structural (geometry and protocol mode), not randomness;
  the single-channel diagnostic uses `Seed` ∈ `{1, 42}` specifically to
  check whether its own small effect is seed-stable.
- Simulation results only; no hardware measurement involved.

## Configuration fragments

`onfi5_conventional.xml`, `onfi6_conventional.xml`, and `onfi6_sca.xml` in
this directory are minimal `Device_Parameter_Set` **fragments**, not the
configs this example itself runs (those are generated by
`generate_configs.py` into `ssdconfig_*.xml`). Each fragment is the exact
`<Flash_Comm_Protocol>`-through-timing block for one ONFI mode, meant to
replace that same block in any complete `ssdconfig.xml` — see
[`../../docs/feature-guides/ONFI.md`](../../docs/feature-guides/ONFI.md)
for the substitution procedure and a standalone runnable example built
from them.

## Modeling assumptions and limitations

- `SCAChannelArbiter::PauseDQBurst` exists and is unit-tested in isolation
  but is never called by any dispatch path in this simulator — SCA's
  modeled benefit is command-granularity DQ-bus sharing only, never
  mid-burst preemption. This example does not describe it as preemptive.
- No SCA/Conventional timing constant here is silicon-validated
  (`docs/feature-guides/ONFI_TIMING_MODEL.md` §9: every ONFI 6.0 SCA
  timing value is spec-cited or vendor-default-derived, never measured
  against real NAND).
- The null result above is specific to this geometry/workload
  combination, not a general claim about SCA.
