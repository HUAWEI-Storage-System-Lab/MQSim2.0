#!/usr/bin/env python3
"""Regenerate the ONFI SCA vs. Conventional figure from results.csv."""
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

rows = {(r["geometry"], r["mode"], int(r["queue_depth"])): float(r["device_response_time_us"])
        for r in csv.DictReader(open(csv_path))}

fig, axes = plt.subplots(1, 2, figsize=(11, 4.5), sharey=True)
for ax, geom, title in zip(axes, ["4lun", "1lun"],
                            ["4 LUNs/channel\n(documented minimum for cross-LUN contention)",
                             "1 LUN/channel\n(no sibling LUN to share the DQ bus with)"]):
    x = [1, 32]
    sca = [rows[(geom, "sca", qd)] for qd in x]
    conv = [rows[(geom, "conventional", qd)] for qd in x]
    width = 0.35
    pos = range(len(x))
    ax.bar([p - width/2 for p in pos], conv, width, label="Conventional", color="#C44E52")
    ax.bar([p + width/2 for p in pos], sca, width, label="SCA", color="#4C72B0")
    ax.set_xticks(list(pos))
    ax.set_xticklabels([f"QD {q}" for q in x])
    ax.set_title(title)
    ax.set_ylabel("Device response time (microseconds)")
    ax.legend()
    ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: ONFI SCA vs. Conventional addressing")
fig.tight_layout()
out_path = out_dir / "onfi_comparison.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
