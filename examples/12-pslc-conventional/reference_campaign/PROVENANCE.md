# Provenance of the files in this directory

**This is not an external literature reproduction.** Both files here are
an unmodified copy of this example's own output from an earlier MQSim
binary, kept for before/after comparison within this repository — not an
independent historical dataset in the sense Examples 11 and 13's WARP
comparisons are. Each copy's SHA-256 was verified against the copy in
this directory.

| File | Contents | SHA-256 |
|---|---|---|
| `original_study4_results.csv` | An earlier binary's measured write-routing and fold-back counts across the same five write-volume points | `e5ff46ec5c0ad4c1969b717faa589604d78016660db10f2fa67a3e5769f0b703` |
| `original_study4_pslc_writebreakdown_overhead.png` | That earlier binary's own figure | `116670a57a7168a3d7ea03b248c3eb1038f472a77716122e9f3ba8997ad28b82` |

**Re-running this example's own `run_experiment.sh` on the current
reference binary no longer reproduces these counts** — the write-staging
admission fix made since this snapshot was taken changes how quickly the
pSLC pool is replenished under sustained write pressure, which
substantially changes the write-routing and fold-back counts this example
measures (see the main README's "Reading the sweep results" section for
the current result and what changed). This directory's files remain only
as a record of what this example measured before that fix, not as a
target the current binary is expected to match. `ssdconfig.xml`,
`workload.xml`, and `workload_template.xml` one directory up are this
example's own independent copies of the current configuration, and
`run_experiment.sh` and `plot_results.py` regenerate a fresh result from
them without reading anything outside this example's own directory.
