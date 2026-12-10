#!/usr/bin/env python3
"""Regenerate the queue-depth sweep figure from results.csv (or a path
passed as the first argument, e.g. _regenerated/results.csv). The figure
is written to _regenerated/ by default -- NEVER the committed example
directory, even when reading the committed results.csv -- pass an
explicit second argument to write it elsewhere instead. See
docs/EXAMPLE_VERIFICATION.md."""
import csv
import sys
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

HERE = Path(__file__).parent
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.csv"
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)

rows = list(csv.DictReader(open(csv_path)))
qd = [int(r["queue_depth"]) for r in rows]
iops = [float(r["iops"]) for r in rows]
drt = [float(r["device_response_time_us"]) for r in rows]

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.5))

ax1.plot(qd, iops, marker="o")
ax1.set_xscale("log", base=2)
ax1.set_xlabel("Queue depth (Average_No_of_Reqs_in_Queue)")
ax1.set_ylabel("IOPS")
ax1.set_title("Throughput vs. queue depth")
ax1.grid(True, which="both", alpha=0.3)

ax2.plot(qd, drt, marker="o", color="firebrick")
ax2.set_xscale("log", base=2)
ax2.set_yscale("log")
ax2.set_xlabel("Queue depth (Average_No_of_Reqs_in_Queue)")
ax2.set_ylabel("Device response time (microseconds)")
ax2.set_title("Latency vs. queue depth")
ax2.grid(True, which="both", alpha=0.3)

fig.suptitle("MQSim 2.0: queue-depth sweep (100% read, random-uniform, QLC)")
fig.tight_layout()
out_path = out_dir / "queue_depth_sweep.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
