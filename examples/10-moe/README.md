# Example 10 — MoE: GPU Expert-Cache Capacity vs. Misses

**Experimental** — part of ongoing AI-workload modeling research, not part
of MQSim 2.0's qualified core feature set. Validation is incomplete and
modeling assumptions and interfaces may change.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how
a result is produced, units, and shared conventions.

## Research question and mechanism

How does GPU expert-cache capacity trade off against SSD-tier load
traffic for a real Mixture-of-Experts (MoE) routing trace? A GPU-side
expert cache sits in front of an SSD-backed expert store; a miss costs a
storage fetch. Sweeping cache capacity from small to full population
shows how hit ratio and per-step time trade off, and separates that from
per-fetch storage latency, which this configuration does not change.

## Experimental setup

`<Trace>` points at `tests/kvgen/measured/routing/gate-capture.routing.jsonl`
(already part of the repository's own test suite): 72 forward-pass steps,
12,267 expert-reference events, against the `dsv2-lite` model's
1,664-expert routed population.

`Gpu_Cache_Experts` is swept across `{64, 156, 389, 832, 1664}` (1,664 =
the full population, i.e. caching everything). `Gpu_Policy=LRU`,
`Gpu_Cache_Per_Layer=false` (pool-wide), `Host_Cache_Experts=0` (a clean
two-tier GPU/SSD split — `GPU_Hits`, `Host_Hits`, and `SSD_Loads` are
mutually exclusive per demand, so with the host tier off, `Host_Hits`
stays 0 and `GPU_Hits + SSD_Loads == Expert_Demands` exactly).
`Model=dsv2-lite`, `Placement=LAYER_MAJOR` (deterministic, no RNG draw).
`Layer_Compute_us=1112.0` and `Host_Per_Expert_us=533.0` are this
deployment's own fitted layer-time intercept and device-charge residual
(`docs/CONFIGURATION_REFERENCE.md`'s MoE section).

## Results and technical interpretation

| `Gpu_Cache_Experts` | `GPU_Hits` | `SSD_Loads` | Hit ratio | `Mean_Fetch_ns` | Mean step time (ms) |
|---:|---:|---:|---:|---:|---:|
| 64 | 0 | 12,267 | 0.0% | 4,945,252 | 962.3 |
| 156 | 2,184 | 10,083 | 17.8% | 4,945,174 | 796.1 |
| 389 | 4,743 | 7,524 | 38.7% | 4,945,129 | 601.4 |
| 832 | 8,645 | 3,622 | 70.5% | 4,945,213 | 304.5 |
| 1664 | 11,057 | 1,210 | 90.1% | 4,945,276 | 121.0 |

`Steps_Executed=72` and `Expert_Demands=12,267` in every run; `GPU_Hits +
SSD_Loads` equals `12,267` exactly in every row.

![Cache capacity sweep](cache_capacity_sweep.png)

**GPU hit ratio rises monotonically** from 0% to 90.1% as capacity rises
— the property a correctly-implemented LRU cache must have.

**`Mean_Fetch_ns` is essentially flat** (4,945,129–4,945,276 ns, a 0.003%
spread) across the whole sweep. `IOFlowMoe.cpp` computes each fetch's
duration as elapsed time from device-command issue to completion, with
`Max_Inflight_Experts=1` (fetches are never pipelined), so each fetch is
an isolated, uncontended device operation whose cost is dominated by one
fixed-size expert transfer. Neither the expert size nor the per-fetch
device-latency model depends on `Gpu_Cache_Experts`, so a flat
`Mean_Fetch_ns` is the mechanical consequence of this configuration, not
an independent finding.

**Mean step time drops 8-fold** (962.3 → 121.0 ms) over the same sweep,
because it reflects how many fetches a step needed — exactly what a
larger cache reduces. `Mean_Fetch_ns`/`Device_Response_Time` measure
storage-fetch latency only; a `Steps_Out` row's `step_ns` (averaged
above) is this generator's own per-forward-pass cost accounting
(fetch time plus the configured compute charges) — not a validated
end-to-end inference-latency model, and not a claim about any real
serving stack's TTFT/TBT. A bigger cache helps by needing fewer fetches
per step, not by making each individual fetch faster.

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
- Fully deterministic under `Placement=LAYER_MAJOR` (no RNG draw); repeat
  runs at the same capacity reproduce the same counts.
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

This capability is experimental: validation is incomplete and modeling
assumptions and interfaces may change.

- `<Seed>` has an effect only under `Placement=RANDOM`; `LAYER_MAJOR` and
  every other placement policy silently ignore a configured seed (see
  `docs/CONFIGURATION_REFERENCE.md`'s MoE section).
- Backend storage-timing fidelity is the same general NAND/FTL model
  every other example uses, not a separately-validated AI-workload-specific
  timing model (`docs/FEATURES.md` §12).
- No claim is made about which specific capacity is "enough" for any real
  deployment — only that the hit-ratio curve behaves as a cache should.
