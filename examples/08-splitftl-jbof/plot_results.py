#!/usr/bin/env python3
"""Regenerate the Split-FTL/JBOF backend-scaling figures from results.csv."""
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

rows = {(r["backends"], r["dpu"]): r for r in csv.DictReader(open(csv_path))}

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.5))

x = [1, 4]
uncapped_iops = [float(rows[(str(d), "uncapped")]["iops"]) for d in x]
capped_iops = [float(rows[(str(d), "capped")]["iops"]) for d in x]
ax1.plot(x, uncapped_iops, marker="o", label="Uncapped DPU")
ax1.plot(x, capped_iops, marker="o", label="DPU capped (2 cores)")
ax1.set_xticks(x)
ax1.set_xlabel("Backend SSD count")
ax1.set_ylabel("IOPS")
ax1.set_title("Throughput vs. backend count")
ax1.legend()
ax1.grid(True, alpha=0.3)

fq = [int(rows[(str(d), "capped")]["fragments_queued_for_core"]) for d in x]
fq_uncapped = [int(rows[(str(d), "uncapped")]["fragments_queued_for_core"]) for d in x]
width = 0.35
pos = range(len(x))
ax2.bar([p - width/2 for p in pos], fq_uncapped, width, label="Uncapped DPU", color="#4C72B0")
ax2.bar([p + width/2 for p in pos], fq, width, label="DPU capped (2 cores)", color="#C44E52")
ax2.set_xticks(list(pos))
ax2.set_xticklabels([str(d) for d in x])
ax2.set_xlabel("Backend SSD count")
ax2.set_ylabel("Fragments_Queued_For_Core")
ax2.set_title("Core-contention evidence")
ax2.legend()
ax2.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: Split-FTL/JBOF backend scaling vs. DPU compute constraint (simulation-based)")
fig.tight_layout()
out_path = out_dir / "backend_scaling.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
