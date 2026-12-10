#!/usr/bin/env python3
"""Regenerate the FDP shared-placement vs. distinct-RUH figures from
results.csv."""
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

rows = {r["placement"]: r for r in csv.DictReader(open(csv_path))}
placements = ["shared", "distinct"]
labels = ["Shared placement\n(same RUH)", "Distinct RUH\n(separate RUH per stream)"]

fig, axes = plt.subplots(1, 3, figsize=(14, 4.5))

ax = axes[0]
gc_moves = [int(rows[p]["total_gc_page_movement"]) for p in placements]
ax.bar(labels, gc_moves, color=["#C44E52", "#4C72B0"])
ax.set_ylabel("Total GC page movement (pages)")
ax.set_title("GC page movement")
ax.grid(True, axis="y", alpha=0.3)

ax = axes[1]
waf = [int(rows[p]["derived_waf_x1000"]) / 1000.0 for p in placements]
ax.bar(labels, waf, color=["#C44E52", "#4C72B0"])
ax.set_ylabel("Derived write amplification factor")
ax.set_title("Write amplification")
ax.grid(True, axis="y", alpha=0.3)

ax = axes[2]
width = 0.35
x = range(len(placements))
hot = [float(rows[p]["device_response_time_write_hot_us"]) for p in placements]
cold = [float(rows[p]["device_response_time_write_cold_us"]) for p in placements]
ax.bar([i - width/2 for i in x], hot, width, label="Hot stream", color="#DD8452")
ax.bar([i + width/2 for i in x], cold, width, label="Cold stream", color="#55A868")
ax.set_xticks(list(x))
ax.set_xticklabels(labels)
ax.set_ylabel("Device response time, write-only (microseconds)")
ax.set_title("Write latency, per stream")
ax.legend()
ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: FDP shared placement vs. distinct RUH (hot/cold streams)")
fig.tight_layout()
out_path1 = out_dir / "fdp_comparison.png"
fig.savefig(out_path1, dpi=120)
print(f"wrote {out_path1}")

# Second figure: per-RUH GC-copy attribution -- explanatory evidence only.
fig2, ax2 = plt.subplots(figsize=(7, 4.5))
ruh_keys = ["gc_copies_ruh_1", "gc_copies_ruh_2", "gc_copies_ruh_10", "gc_copies_no_ruh"]
ruh_labels = ["RUH 1\n(hot)", "RUH 2\n(cold, distinct only)", "RUH 10\n(internal default)", "No RUH"]
x2 = range(len(ruh_keys))
sharedv = [int(rows["shared"][k]) for k in ruh_keys]
distinctv = [int(rows["distinct"][k]) for k in ruh_keys]
ax2.bar([i - width/2 for i in x2], sharedv, width, label="Shared placement", color="#C44E52")
ax2.bar([i + width/2 for i in x2], distinctv, width, label="Distinct RUH", color="#4C72B0")
ax2.set_xticks(list(x2))
ax2.set_xticklabels(ruh_labels)
ax2.set_ylabel("GC copies attributed")
ax2.set_title("Per-RUH GC-copy attribution (explanatory, not proof of isolation)")
ax2.legend()
ax2.grid(True, axis="y", alpha=0.3)
fig2.tight_layout()
out_path2 = out_dir / "fdp_ruh_attribution.png"
fig2.savefig(out_path2, dpi=120)
print(f"wrote {out_path2}")
