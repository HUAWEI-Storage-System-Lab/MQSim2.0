# Example 3 — One-Shot (Full-Sequence) Programming

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

What does collapsing a QLC wordline's four-pass program sequence into a
single one-shot operation change, mechanistically (how many physical
program commands are issued) and in write-request host latency, measured
within a mixed read/write workload (not a write-only one)?

## Experimental setup

Same QLC geometry in both runs; only `One_Shot_Programming_Enabled`
(`true`/`false`) differs. Write-heavy workload (70% write), 50,000
requests, `Seed=798`.

Program-command counters carry a known accounting caveat once garbage
collection is active on the same device: every counter in this family
(both the one-shot-specific pair and the ordinary pair) matches an
independent reference only while `Total_GC_Executions=0`. `run_experiment.sh`
checks this precondition on every run and refuses to treat the command
counts as trustworthy if it doesn't hold; `plot_results.py` omits the
command-count panel entirely if the precondition fails. For this example's
own configuration, `Total_GC_Executions=0` in both runs — this geometry and
request count never fill the device enough to trigger GC — so the command
counts below are reliable here specifically. If the geometry or request
count changes, this check must pass again before the command-count figure
is trusted.

## Results and technical interpretation

| | One-shot ON | One-shot OFF |
|---|---:|---:|
| Requests serviced | 50,000/50,000 | 50,000/50,000 |
| `Total_GC_Executions` | 0 | 0 |
| `Issued_UserIO_Flash_Program_Transaction` | 35,061 | 35,061 |
| `Device_Response_Time_Write` (µs) | 10,718.0 | 22,252.4 |
| One-shot commands (`Issued_Single_Plane_One_Shot_Program_CMD` + `Issued_Multiplane_One_Shot_Program_CMD`) | 8,593 + 131 = 8,724 | — |
| Ordinary program commands (`Issued_Single_Flash_Program_CMD` + `Issued_Flash_Multiplane_Program_CMD`) | — | 22,784 + 5,713 = 28,497 |

![One-shot comparison](one_shot_comparison.png)

With one-shot enabled, every program command is issued through the
one-shot counters and the ordinary counters read zero — the FTL routes
writes through one path or the other, never a mix, for this configuration.
`Issued_UserIO_Flash_Program_Transaction` is identical between the two
runs — the same number of underlying page-program operations were needed
either way; one-shot only changes how many physical *commands* that work
is bundled into.

**Command collapse.** 8,724 one-shot commands vs. 28,497 ordinary ones is
a 3.27× reduction. ON bundles 35,061 / 8,724 ≈ 4.02 transactions per
command — close to the geometry's own 4-page wordline, i.e. each one-shot
command covers close to exactly one wordline with little additional
multiplane bundling on top. OFF bundles only 35,061 / 28,497 ≈ 1.23
transactions per command: with the write-staging admission fix now in
effect (transactions are admitted into the finite SRAM/DRAM staging
buffers a few at a time, as capacity allows, rather than all at once), far
fewer transactions are simultaneously staged and ready for the TSU to
group into multiplane commands, so ordinary programming now issues mostly
single-plane commands (22,784 of 28,497). One-shot's own per-command
grouping is keyed on wordline, not on how many transactions are
concurrently staged, which is why its bundling ratio stays near the
geometry-determined 4:1 regardless.

**Write latency: one-shot is roughly half**, robustly across seeds. The
committed run (`Seed=798`) shows ON at 10,718.0 µs vs. OFF at 22,252.4 µs
— OFF roughly 2.08× ON. Checked at two additional seeds, same
configuration otherwise:

| Seed | ON (µs) | OFF (µs) | OFF / ON |
|---:|---:|---:|---:|
| 798 | 10,718.0 | 22,252.4 | 2.08 |
| 1 | 10,689.3 | 22,204.9 | 2.08 |
| 42 | 10,822.5 | 22,621.6 | 2.09 |

The direction and approximate magnitude hold across all three seeds. The
mechanism follows directly from the command-collapse result above: fewer,
larger physical commands under one-shot reduce the transactions'
exposure to the per-command dispatch and staging-admission overhead that
now dominates write-request latency in this configuration, independent of
seed.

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
- `Seed=798` in the committed run; the seed table above re-runs the same
  configuration at two additional seeds to check directional robustness.
- Simulation results only; no hardware measurement involved.

## Modeling assumptions and limitations

- The command-count comparison is conditioned on `Total_GC_Executions=0`,
  verified above — see `docs/SUPPORT_AND_LIMITATIONS.md` item 5 for the
  underlying, pre-existing, disclosed accounting caveat these counters
  carry once GC is active. No claim is made about what these counters
  would show under GC pressure; that configuration was not run here.
- Both runs' absolute latencies reflect the finite write-staging
  SRAM/DRAM capacity and its segmented admission policy
  (`docs/CONFIGURATION_REFERENCE.md`'s write-staging section): this is why
  both ON and OFF latencies are far higher, and OFF's command mix is far
  more single-plane, than a device with unlimited staging capacity would
  show. The ON/OFF *comparison* is still valid — both runs share the same
  staging configuration — but neither absolute number should be read as a
  device-latency figure independent of that configuration.
