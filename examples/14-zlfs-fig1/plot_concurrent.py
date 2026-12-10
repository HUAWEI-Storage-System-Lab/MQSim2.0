#!/usr/bin/env python3
"""Render concurrent_zone_diagnostic.csv (genuinely concurrent zone
access via independent flows) as concurrent_zone_scaling.png. Unlike the
main sweep's single-flow sequential-zone-traversal mechanism, under which
only writes scale at all, both read and write throughput here rise with
zone count -- but not by the same amount or the same way: writes scale
exactly linearly to the device's 16-channel ceiling (16.0x bandwidth at
16 zones vs. 1), while reads rise super-linearly at low zone counts (6.6x
bandwidth at 4 zones, not 4x) and then fall short of the channel ceiling
at the top (14.2x at 16 zones, not 16x) -- a real, measured difference in
shape, not merely in magnitude. The title/labels below say so explicitly
rather than describing both as scaling "to 16 channels" alike (see
README.md's "Scientific interpretation" for the mechanism)."""
import csv
import sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from pathlib import Path

HERE = Path(__file__).parent
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "concurrent_zone_diagnostic.csv"
# Figures are written to _regenerated/ by default -- NEVER the committed
# example directory, even when reading the committed CSV (pass an
# explicit second argument to override) -- see docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)
with open(csv_path) as f:
    rows = list(csv.DictReader(f))

fig, axes = plt.subplots(1, 2, figsize=(12, 4.5))

ax = axes[0]
for workload, color, label in [("write_4k", "#4C72B0", "WRITE 4 KiB"), ("read_4k", "#8172B2", "READ 4 KiB")]:
    rs = sorted((r for r in rows if r["workload"] == workload and r["topology"] == "a"), key=lambda r: int(r["n_zones"]))
    ns = [int(r["n_zones"]) for r in rs]
    bw = [float(r["total_bandwidth_bps"]) / 1e6 for r in rs]
    ax.plot(ns, bw, marker="o", label=label, color=color)
ax.axvline(16, color="gray", linestyle="--", linewidth=1, label="device channel count (16)")
ax.set_xscale("log", base=2)
ax.set_xlabel("Concurrently active zones (N independent flows)")
ax.set_ylabel("Aggregate throughput (MB/s)")
ax.set_title("Genuine concurrent zone access:\nwrites scale linearly to 16 channels; reads rise but fall short")
ax.legend(fontsize=9)
ax.grid(True, alpha=0.3, which="both")

ax = axes[1]
for topology, color, label in [("a", "#4C72B0", "Topology A (8 dies/chip)"), ("b", "#C44E52", "Topology B (8 chips/channel)")]:
    rs = sorted((r for r in rows if r["workload"] == "write_4k" and r["topology"] == topology), key=lambda r: int(r["n_zones"]))
    if not rs:
        continue
    ns = [int(r["n_zones"]) for r in rs]
    bw = [float(r["total_bandwidth_bps"]) / 1e6 for r in rs]
    ax.plot(ns, bw, marker="s", label=label, color=color)
ax.set_xscale("log", base=2)
ax.set_xlabel("Concurrently active zones (N independent flows)")
ax.set_ylabel("Aggregate write throughput (MB/s)")
ax.set_title("Topology A vs. B under genuine concurrency\n(cross-validates the sequential-sweep finding)")
ax.legend(fontsize=9)
ax.grid(True, alpha=0.3, which="both")

fig.suptitle("MQSim 2.0 Example 14: genuinely concurrent zone access, independent flows", fontsize=10)
fig.tight_layout()
out_path = out_dir / "concurrent_zone_scaling.png"
fig.savefig(out_path, dpi=130)
print(f"wrote {out_path}")
