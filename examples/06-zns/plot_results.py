#!/usr/bin/env python3
"""Regenerate the conventional (FDP-enabled, non-FDP) vs. ZNS write-
amplification and zone-census figures from results.csv. All three rows are
produced by run_experiment.sh from a live simulator run; no value here is
assumed or hardcoded -- see README.md for how each number was verified."""
import csv
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

import sys
from pathlib import Path
HERE = Path(__file__).parent
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.csv"
# Figures are written to _regenerated/ by default -- NEVER the committed
# example directory, even when reading the committed CSV (pass an
# explicit second argument to override) -- see docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)

rows = {r["config"]: r for r in csv.DictReader(open(csv_path))}

fig, axes = plt.subplots(1, 2, figsize=(12, 4.5))

ax = axes[0]
labels = [
    "Conventional\nFDP-enabled",
    "Conventional\nnon-FDP",
    "ZNS\n(sequential + reset)",
]
keys = ["conventional_fdp", "conventional_nonfdp", "zns"]
waf = [int(rows[k]["derived_waf_x1000"]) / 1000.0 for k in keys]
gc_exec = [int(rows[k]["total_gc_executions"]) for k in keys]
colors = ["#C44E52", "#DD8452", "#4C72B0"]
# Plotting raw WAF with a bar chart starting at 0 makes all three
# bars look visually identical -- every WAF here is within 2.2% of 1.0, so
# the "interesting" part (the additional programming overhead beyond the
# ideal WAF=1.0 floor every config shares) is a sliver at the very top of
# a bar that is otherwise 98%+ full height regardless of config. Plotting
# the EXCESS over 1.0 instead makes the real, if small, difference visible
# as bar height directly, with the actual WAF value annotated on each bar.
waf_excess = [w - 1.0 for w in waf]
bars = ax.bar(labels, waf_excess, color=colors)
headroom = max(waf_excess) * 1.35 if max(waf_excess) > 0 else 1.0
ax.set_ylim(0, headroom)
for i, (w, g) in enumerate(zip(waf, gc_exec)):
    ax.text(i, waf_excess[i] + headroom * 0.04,
             f"WAF {w:.3f}\nGC execs: {g}", ha="center", fontsize=9)
ax.set_ylabel("Additional programming overhead (WAF − 1.0)")
sectors = rows["zns"]["logical_sectors_written"]
ax.set_title(f"Programming overhead above WAF=1.0\n(same logical write volume, {sectors} sectors)", fontsize=10)
ax.grid(True, axis="y", alpha=0.3)

ax = axes[1]
zns_census = {k: int(rows["zns"][k]) for k in ["zones_full", "zones_empty", "zones_imp_open"]}
zns_labels = ["FULL", "EMPTY", "IMP_OPEN"]
zns_vals = [zns_census["zones_full"], zns_census["zones_empty"], zns_census["zones_imp_open"]]
ax.bar(zns_labels, zns_vals, color="#55A868")
ax.set_ylabel("Zone count")
ax.set_title(f"ZNS zone census at end of run (of {rows['zns']['total_zones']} total zones)")
ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: Conventional (FDP-enabled / non-FDP) random overwrite vs. ZNS sequential + reset")
fig.tight_layout(rect=(0, 0, 1, 0.94))
out_path = out_dir / "zns_vs_conventional.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
