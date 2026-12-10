#!/usr/bin/env python3
"""Regenerate the NAND-technology read-latency figure from results.csv.

Write-side latency is deliberately NOT plotted here: Device_Response_Time_Write
is structurally identical across all three technologies (see README's "An
unexpected result, traced end to end through the write path"), and no
reliable existing statistic was found to substitute for it -- plotting one
anyway would misrepresent a limitation as a result."""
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

rows = {(r["technology"], r["study"]): r for r in csv.DictReader(open(csv_path))}
techs = ["slc", "tlc", "qlc"]
labels = [t.upper() for t in techs]

read_us = [float(rows[(t, "readonly")]["device_response_time_us"]) for t in techs]

fig, ax = plt.subplots(figsize=(6, 4.5))
ax.bar(labels, read_us, color=["#4C72B0", "#55A868", "#C44E52"])
ax.set_ylabel("Device response time, read-only (microseconds)")
ax.set_title("Read latency by NAND technology\n(FEMU-derived per-pass timing)")
ax.grid(True, axis="y", alpha=0.3)

fig.tight_layout()
out_path = out_dir / "latency_by_technology.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
