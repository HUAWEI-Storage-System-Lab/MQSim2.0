#!/usr/bin/env python3
"""Regenerate the one-shot programming figures from results.csv."""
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

rows = {r["mode"]: r for r in csv.DictReader(open(csv_path))}
on, off = rows["on"], rows["off"]

gc_ok = on["total_gc_executions"] == "0" and off["total_gc_executions"] == "0"

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.5))

ax1.bar(["One-shot ON", "One-shot OFF"],
        [float(on["device_response_time_write_us"]), float(off["device_response_time_write_us"])],
        color=["#4C72B0", "#C44E52"])
ax1.set_ylabel("Device response time, write-only (microseconds)")
ax1.set_title("Write-only latency")
ax1.grid(True, axis="y", alpha=0.3)

if gc_ok:
    on_total = int(on["one_shot_single_cmd"]) + int(on["one_shot_multi_cmd"])
    off_total = int(off["ordinary_single_cmd"]) + int(off["ordinary_multiplane_cmd"])
    ax2.bar(["One-shot ON\n(one-shot commands)", "One-shot OFF\n(ordinary commands)"],
            [on_total, off_total], color=["#4C72B0", "#C44E52"])
    ax2.set_ylabel("Program commands issued")
    ax2.set_title("Command count\n(Total_GC_Executions=0 confirmed both runs)")
else:
    ax2.text(0.5, 0.5, "Command counts omitted:\nTotal_GC_Executions != 0\n(see README)",
              ha="center", va="center", transform=ax2.transAxes)
    ax2.set_title("Command count -- not shown")
ax2.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0: one-shot (full-sequence) QLC programming")
fig.tight_layout()
out_path = out_dir / "one_shot_comparison.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
