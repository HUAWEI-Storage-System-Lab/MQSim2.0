# Example 4 — pSLC: Burst Acceleration vs. Sustained Fold-Back

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

What does pSLC change about write latency and throughput, and does that
change hold up once the fast-mode pool fills and fold-back starts moving
pages back to native QLC — or only during a short burst that never reaches
that point? A pSLC-enabled device and a matched pSLC-off device are
compared under both regimes.

## Experimental setup

Both configs start from the shared `tests/storage/fixtures/gc_pressure`
fixture (2 channels × 1 chip × 2 dies × 4 planes × 64 blocks/plane × 64
pages/block QLC, workload restricted to `Plane_IDs=0,1`). `NVMeFDPEnabled=
false` in both: basic pSLC and FDP cannot coexist
(`docs/feature-guides/PSLC.md`), so FDP is off here rather than attempted.

- **pSLC on**: `pSLC_Enabled=true`, `pSLC_Reservation_Percent=10`,
  `pSLC_Read/Program/Erase_Latency_ns=50000/200000/3000000`,
  `pSLC_Max_Erase_Count=50000`, `Overprovisioning_Ratio=0.30` — the
  parameters `docs/feature-guides/PSLC.md`'s own worked QLC example uses.
  `Overprovisioning_Ratio=0.30` is not arbitrary: this geometry's default
  `0.07` makes the pSLC configuration infeasible (`ERROR: pSLC
  configuration is invalid: ... the native pool has 57 blocks per plane,
  of which 13 are reserved for GC/fold-back headroom ..., leaving 44 for
  data -- but the device's full host-visible capacity requires at least
  55 native blocks per plane`) — `0.30` is the minimum raise that makes
  this geometry's pSLC pool feasible at all.
- **pSLC off**: same geometry, no pSLC fields, `Overprovisioning_Ratio=
  0.30` — matched to pSLC-on's own ratio (see capacity calibration below).
- **Short burst**: `Initial_Occupancy_Percentage=0`, 1,200 requests;
  reaches only 67% of the pSLC pool's occupancy with `Foldback_Victims=0`
  — a real margin under the pool's 80% high watermark.
- **Sustained**: the fixture's unmodified parameters —
  `Initial_Occupancy_Percentage=85`, 30,000 requests, `Seed=6533`.
  `Enabled_Preconditioning` stays at the fixture's default (`false`) in
  both burst and sustained configs: this fixture's GC/fold-back pressure
  already comes from the write volume itself (the unmodified base fixture
  gives `Total_GC_Executions=95` with preconditioning disabled), so
  `Initial_Occupancy_Percentage` is simply not applied while
  preconditioning is off — the device starts empty and fills during the
  run. `Enabled_Preconditioning=true` combined with this workload's
  `Initial_Occupancy_Percentage=85` fails outright on this geometry (only
  2 of 4 planes in use): `ERROR: Preconditioning cannot place 3243 valid
  pages in plane (0,0,0,0): they need at least 51 blocks even fully
  packed, but only 20 of the pool's 31 free blocks are available ...` —
  which is why `Enabled_Preconditioning=true` is used **only** on a
  separate, 0%-occupancy capacity-probe config/workload pair
  (`*_probe.xml`), never combined with the real sustained run.

Held constant: QLC native NAND timing (`Page_Program_Latency_*=
1,215,000ns`, `Page_Read_Latency_LSB/CSB/MSB=63,000/78,000/78,000ns`,
`Block_Erase_Latency=10,000,000ns`, `One_Shot_Programming_Enabled=true`),
channel/die/plane geometry, `Seed`, `Working_Set_Percentage=10`,
`Read_Percentage=50`, queue depth 32.

### Capacity calibration

Read back from a dedicated 0%-occupancy probe run of each config
(`ssdconfig_*_probe.xml` + `workload_probe.xml`, `Enabled_Preconditioning=
true` — the only use of that flag in this example):

| | pSLC on | pSLC off |
|---|---:|---:|
| `Overprovisioning_Ratio` | 0.30 | 0.30 |
| `Resolved_Blocks_Per_Plane` (pSLC pool) | 7 | — (no separate pool) |
| `Native_Blocks_Per_Plane` | 57 | 64 (whole raw pool) |
| `Host_Visible_Capacity_Pages` | 42,112 | — (pSLC-specific field) |
| `Usable_Logical_Page_Capacity` (workload-level, 2 of 4 planes) | 22,938 | 22,938 |

At matched `Overprovisioning_Ratio=0.30`, the two configs' host-visible
logical capacity is exactly equal (22,938 pages both sides) — but they
are **not** equivalent in native free-space structure even though this
headline number matches:

- pSLC off's entire 64 blocks/plane form one undivided pool; `0.30`
  splits that single pool into spare and user-data blocks directly.
- pSLC on permanently carves 7 of those 64 blocks/plane into a dedicated
  pSLC pool (with its own further internal reserve — 10 GC-threshold
  blocks + 1 write-frontier block + 2 fold-back-reserve blocks), leaving
  only 57 blocks/plane for the native QLC pool that `0.30` is applied to.

So pSLC-on's native pool manages the same user-visible capacity out of
10.94% fewer physical blocks (57 vs. 64) than pSLC-off's — the pSLC pool
is a real, permanent allocation out of the same raw NAND, not spare
capacity that would otherwise go unused. "Capacity-matched" means the
host sees the same number of logical pages either way, not that the two
configs have the same raw free space to work with.

## Results and technical interpretation

| | pSLC off, burst | pSLC on, burst | pSLC off, sustained | pSLC on, sustained |
|---|---:|---:|---:|---:|
| Requests serviced | 1,200/1,200 | 1,200/1,200 | 30,000/30,000 | 30,000/30,000 |
| `Device_Response_Time_Write` (µs) | 2,007.8 | 2,731.6 | 21,887.3 | 16,333.4 |
| `IOPS_Write` | 115.08 | 115.15 | 612.20 | 722.53 |
| `Total_GC_Executions` | 0 | 0 | 0 | 0 |
| `PSLC_Host_Writes` | — | 588 | — | 14,983 |
| `PSLC_Native_Bypass_Writes` | — | 0 | — | 2 |
| `PSLC_Max_Occupancy_Percent` (end-of-run high water mark) | — | 67 | — | 80 |
| `Foldback_Victims` | — | 0 | — | 898 |
| `Foldback_Pages_Read` / `_Written` | — | 0 / 0 | — | 10,983 / 10,983 |
| `PSLC_Blocks_Reclaimed` | — | 0 | — | 898 |
| `PSLC_Erase_Count` | — | 0 | — | 898 |

`PSLC_Max_Occupancy_Percent` is an end-of-run high-water-mark scalar, not
a time series.

![pSLC write latency and IOPS](pslc_latency_iops.png)
![pSLC admission and fold-back aggregates](pslc_foldback_aggregates.png)

### pSLC is slower here, in both regimes — and the mechanism is traceable

pSLC's own per-operation NAND timing is strictly faster than native
QLC's at every operation this example touches — program 200,000ns vs.
1,215,000ns (6.1×), read 50,000ns vs. 63,000–78,000ns, erase 3,000,000ns
vs. 10,000,000ns — yet measured `Device_Response_Time_Write` is **higher**
with pSLC on than off in both the burst (2,731.6 vs. 2,007.8 µs, +36%)
and sustained (16,333.4 vs. 21,887.3 µs — here off is the slower side)
regimes. Fold-back cannot be the explanation for the burst result: burst
has `Foldback_Victims=0` and still shows pSLC slower.

Comparing program-command issuance (with the density-mode gate applied —
a native and a pSLC candidate sharing a physical WordlineID on different
planes of the same die are bundled into one physical command only if
they also share the same block density):

| | pSLC off, burst | pSLC on, burst | pSLC off, sustained | pSLC on, sustained |
|---|---:|---:|---:|---:|
| `Issued_Single_Plane_One_Shot_Program_CMD` | 139 | 574 | 3,818 | 17,359 |
| `Issued_Multiplane_One_Shot_Program_CMD` | 56 | 7 | 104 | 187 |
| `Issued_UserIO_Flash_Program_Transaction` | 588 | 588 | 14,985 | 14,985 |

pSLC off bundles a substantial share of its write transactions into
multiplane one-shot commands; pSLC on issues almost exclusively
single-plane commands, in both regimes. `TSUBase::EffectiveOneShotBundleSize`
(`src/ssd/TSUBase.cpp`) returns `1` for any block in
`BlockDensityMode::PSLC`, and `oneShotBundleSize` (QLC's 4-bit-per-cell
wordline bundle) for every other block — pSLC writes select real pSLC
behavior (explicit latencies, one bit-plane per wordline, never native
one-shot bundling). This is the dominant explanation for pSLC's higher
command count and higher latency here: pSLC's per-operation latency
advantage is real, but in this device geometry and queue depth, the
command-level parallelism native QLC gets from one-shot/multiplane
bundling is worth more than pSLC's lower per-op latency, so net
end-to-end write latency goes the other way.

**This example does not conclude pSLC never helps write latency** — only
that in this specific geometry, queue depth, and request-size
combination, with the guide's own documented parameters, it measurably
does not, and the mechanism is the bundling trade-off above, not a
defect.

**What pSLC does demonstrably do here**: in the sustained run, 14,983 of
the 14,985 write transactions land in the pSLC pool as `PSLC_Host_Writes`,
only 2 bypass it directly to native QLC (`PSLC_Native_Bypass_Writes`),
and 898 fold-back events move 10,983 pages back out of the pSLC pool into
native QLC, each costing a real erase (`PSLC_Erase_Count=898` matches
`PSLC_Blocks_Reclaimed=898` exactly). The burst run shows none of this
reclamation activity (`Foldback_Victims=0`, `PSLC_Native_Bypass_Writes=0`
— every burst write fit in the pool) — the clean before/after contrast
this example demonstrates, even though the latency comparison runs
opposite to what the per-operation timing numbers alone would suggest.

### IOPS, queue depth, and the measurement-interval mismatch

The burst row reports `IOPS_Write≈115` and `Device_Response_Time_Write≈
2,000–2,730 µs` against a configured queue depth of 32. Applying Little's
Law naively to those two numbers (concurrency = throughput × latency)
gives `115 × 0.002 ≈ 0.23` outstanding requests — nowhere near 32. This
resolves to a measurement-interval mismatch, not an accounting defect.

`IOPS` (and `IOPS_Write`, `IOPS_Read`) are computed over this flow's
entire reported lifetime (`Lifetime_Seconds`) — per the field's own
source comment (`src/host/IOFlows/IOFlowBase.cpp`), the denominator is
`Simulator->Time()` at report time, including any interval before this
flow's first event and any idle tail after its last. For this burst
workload, `Lifetime_Seconds≈5.1`s, but `Workload_Window_Seconds` — the
sub-interval the engine identifies as when this flow was actually
submitting and completing requests — is only ≈0.079–0.107s, roughly
50–65× shorter. (Re-running the same burst configuration with
`Total_Requests_To_Generate` lowered from 1,200 to 10 leaves
`Lifetime_Seconds` almost unchanged — 5.0037s vs. 5.1096s — while
`Workload_Window_Seconds` shrinks proportionally — 0.000512s vs.
0.078692s — confirming `Lifetime_Seconds` here is dominated by a largely
fixed component unrelated to this flow's own request count.)

Applying Little's Law to the *compatible* pair of fields —
`IOPS_Workload_Window` and its matching `Workload_Window_Seconds`
denominator — resolves the apparent contradiction:

| | off, burst | on, burst | off, sustained | on, sustained |
|---|---:|---:|---:|---:|
| `IOPS_Workload_Window` (aggregate) | 15,200.1 | 11,191.7 | 1,540.3 | 1,906.1 |
| `Device_Response_Time` (µs, aggregate) | 2,081 | 2,818 | 20,769 | 16,785 |
| Implied concurrency | 31.63 | 31.54 | 31.99 | 31.99 |

All four configurations resolve to ≈31.5–32.0 outstanding requests,
matching the configured queue depth of 32 (the small shortfall is
expected: queue depth 32 is the generator's own *target*, not a value
every instant of the run holds exactly). The table's headline `IOPS_Write`
figures are accurate for what they measure (total write throughput
including read-around-it time, averaged over each flow's full reported
lifetime) but are **not** the statistic to compare against a configured
queue depth — `IOPS_Workload_Window` is, and it only captures throughput
during the active window, not the full physical drain cost that follows
it (see next). `results.csv` records both (`iops_write` and
`iops_workload_window`, alongside `lifetime_seconds`,
`workload_window_seconds`, `device_response_time_us`, and
`implied_concurrency`).

The ≈5.0s gap between `Lifetime_Seconds` and `Workload_Window_Seconds`
present in all four of this example's scenarios is `TSUBase`'s one-shot
wordline-buffer expiration timeout (`oneShotBufferTimeout`, a fixed
5,000,000,000ns, firing to flush a genuinely incomplete trailing one-shot bundle
that nothing else arrives to complete before the workload ends. Every one
of this example's four scenarios leaves at least one wordline's trailing
bundle incomplete at the natural end of its workload, so the timeout
fires in all four, independent of pSLC on/off or burst/sustained; it is
not shortened or reopened here. A second, narrower issue in the same
mechanism — an already-obsolete one-shot expiration event can still
extend `Lifetime_Seconds` if it happens to be the temporally last event
in a run — is a known, documented, unfixed limitation; it is confirmed not to be the
cause of this example's own ≈5.0s gaps (all four scenarios hit the
legitimate timeout case, not the obsolete-event case) and does not affect
any conclusion above, since every comparison here uses either
`Device_Response_Time*`/command-count fields (per-request averages,
unaffected by this denominator question) or workload-window-scoped IOPS
fields (immune to it by construction).

## Reproduction instructions

```
$ python3 generate_configs.py         # only needed if you change the base fixture
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

`run_experiment.sh` writes its fresh output to `_regenerated/results.csv`
and `_regenerated/capacity_calibration.txt` (gitignored, disposable),
never to the committed files above — see
[`../../docs/EXAMPLE_VERIFICATION.md`](../../docs/EXAMPLE_VERIFICATION.md).
`plot_results.py` with no argument replots the committed reference; pass
`_regenerated/results.csv` to plot your own run.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- `Seed=6533`, identical across the burst and sustained pairs (from the
  shared `gc_pressure` fixture).
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- `Total_GC_Executions=0` in every run here — this configuration's write
  volume and geometry never trigger conventional block-level GC in the
  window this example runs; fold-back is a separate, pSLC-pool-specific
  reclamation path (`Foldback_*` counters move independently of
  `Total_GC_Executions`), not evidence that pSLC eliminates GC pressure
  in general.
- The write-latency result is reported for this specific geometry, queue
  depth (32), and 1/4-page request size; the bundling trade-off above
  depends on this device's plane/channel count and is not claimed to
  generalize to every geometry or request size.
- `IOPS_Write` is nearly identical between pSLC on/off in the burst run
  (115.15 vs. 115.08) despite the latency gap, consistent with the
  workload's queue depth.
- Capacity calibration above is exact for this one geometry/ratio
  combination; it is not a general claim that pSLC and non-pSLC
  configurations always match in host-visible capacity at any
  `Overprovisioning_Ratio`.
- The fixed, five-second one-shot buffer expiration timeout accounts for
  the ≈5.0s `Lifetime_Seconds` vs. `Workload_Window_Seconds` gap in every
  scenario here (explained above); it is not modified, shortened, or
  reopened by this example. A separate, narrower obsolete-event-lifetime
  limitation exists in the same mechanism, confirmed not to be the
  cause of this example's own gaps, and remains unfixed.
