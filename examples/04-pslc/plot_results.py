#!/usr/bin/env python3
"""Regenerate the pSLC burst/sustained write-latency and IOPS figures from
results.csv. Bar charts of burst-vs-sustained aggregates only -- no
time-series plot of PSLC_Max_Occupancy_Percent, which is an end-of-run
high-water-mark scalar, not a time-resolved quantity."""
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

rows = {(r["config"], r["workload"]): r for r in csv.DictReader(open(csv_path))}

fig, axes = plt.subplots(1, 2, figsize=(11, 4.5))

ax = axes[0]
workloads = ["burst", "sustained"]
x = range(len(workloads))
width = 0.35
off = [float(rows[("pslc_off", w)]["device_response_time_write_us"]) for w in workloads]
on = [float(rows[("pslc_on", w)]["device_response_time_write_us"]) for w in workloads]
ax.bar([p - width/2 for p in x], off, width, label="pSLC off", color="#C44E52")
ax.bar([p + width/2 for p in x], on, width, label="pSLC on", color="#4C72B0")
ax.set_xticks(list(x))
ax.set_xticklabels(["Short burst\n(no fold-back)", "Sustained\n(fold-back active)"])
ax.set_ylabel("Device response time, write-only (microseconds)")
ax.set_title("Write latency")
ax.legend()
ax.grid(True, axis="y", alpha=0.3)

ax = axes[1]
off_iops = [float(rows[("pslc_off", w)]["iops_write"]) for w in workloads]
on_iops = [float(rows[("pslc_on", w)]["iops_write"]) for w in workloads]
ax.bar([p - width/2 for p in x], off_iops, width, label="pSLC off", color="#C44E52")
ax.bar([p + width/2 for p in x], on_iops, width, label="pSLC on", color="#4C72B0")
ax.set_xticks(list(x))
ax.set_xticklabels(["Short burst\n(no fold-back)", "Sustained\n(fold-back active)"])
ax.set_ylabel("IOPS, write-only")
ax.set_title("Write throughput")
ax.legend()
ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: pSLC on vs. off -- burst vs. sustained")
fig.tight_layout()
out_path1 = out_dir / "pslc_latency_iops.png"
fig.savefig(out_path1, dpi=120)
print(f"wrote {out_path1}")

# Second figure: pSLC-on's own admission/occupancy/fold-back aggregates,
# burst vs. sustained -- explanatory evidence, not a time series.
fig2, ax2 = plt.subplots(figsize=(7, 4.5))
metrics = ["pslc_host_writes", "pslc_native_bypass_writes", "foldback_victims"]
labels = ["pSLC host writes", "Native bypass writes", "Fold-back victims"]
burst_vals = [float(rows[("pslc_on", "burst")][m]) for m in metrics]
sustained_vals = [float(rows[("pslc_on", "sustained")][m]) for m in metrics]
x2 = range(len(metrics))
ax2.bar([p - width/2 for p in x2], burst_vals, width, label="Burst", color="#55A868")
ax2.bar([p + width/2 for p in x2], sustained_vals, width, label="Sustained", color="#8172B2")
ax2.set_xticks(list(x2))
ax2.set_xticklabels(labels)
ax2.set_ylabel("Count")
ax2.set_title("pSLC admission and fold-back aggregates (end-of-run totals)")
ax2.legend()
ax2.grid(True, axis="y", alpha=0.3)
fig2.tight_layout()
out_path2 = out_dir / "pslc_foldback_aggregates.png"
fig2.savefig(out_path2, dpi=120)
print(f"wrote {out_path2}")
