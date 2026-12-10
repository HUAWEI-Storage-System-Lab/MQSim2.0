#!/usr/bin/env python3
"""Regenerate the MoE expert-cache capacity figures from results.csv."""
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

rows = list(csv.DictReader(open(csv_path)))
cap = [int(r["gpu_cache_experts"]) for r in rows]
hit_ratio = [float(r["hit_ratio"]) * 100 for r in rows]
mean_step_ms = [float(r["mean_step_ns"]) / 1e6 for r in rows]

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.5))

ax1.plot(cap, hit_ratio, marker="o", color="#4C72B0")
ax1.set_xscale("log")
ax1.set_xlabel("GPU_Cache_Experts")
ax1.set_ylabel("GPU hit ratio (%)")
ax1.set_title("Cache capacity vs. GPU hit ratio")
ax1.grid(True, which="both", alpha=0.3)

ax2.plot(cap, mean_step_ms, marker="o", color="#C44E52")
ax2.set_xscale("log")
ax2.set_xlabel("GPU_Cache_Experts")
ax2.set_ylabel("Mean step time (ms)")
ax2.set_title("Cache capacity vs. mean step time\n(NOT the same as fetch latency -- see README)")
ax2.grid(True, which="both", alpha=0.3)

fig.suptitle("MQSim 2.0: MoE GPU expert-cache capacity (real vLLM+SSD-tier capture, 12,267 demands)")
fig.tight_layout()
out_path = out_dir / "cache_capacity_sweep.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
