#!/usr/bin/env python3
"""Render the five Z-LFS Figure 1-inspired throughput curves (left panel,
from results.csv or a path passed as the first argument) plus the
per-chip execution-time diagnostic (right panel, from
channel_utilization_diagnostic.csv -- see diagnose_concurrency.py).

Left panel: throughput (Bandwidth = Bytes_Transferred / Lifetime_Seconds,
the simulator's own engine-lifetime clock, read once the whole run's event
queue -- including every NAND operation -- has fully drained) vs. active
zone count, one curve per workload.

Right panel: each engaged CHIP's Fraction_of_Time_in_Execution (die-array
execution time, NOT channel-bus busy time -- FlashChip::ReportResultsInXML
emits one element per chip, not per channel; this example's own main-sweep
topology happens to use 1 chip/channel, so the chip and channel counts
coincide here, but they remain different simulated resources -- see
README.md's "What 'channels reached' does and does not show") over the
run's full Lifetime_Seconds, for one representative write and one
representative read pattern. This replaces an earlier version's "distinct
channels engaged" panel, which only showed that a channel was touched at
some point during the whole run -- true for both reads and writes
regardless of whether they ever executed simultaneously, and not actually
evidence of parallelism. The fraction plotted here does distinguish the
two cases: it stays close to each pattern's own single-zone value under
genuine multi-chip overlap (writes) and drops in proportion to
1/zone-count under none (reads).
"""
import csv
import sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from pathlib import Path

HERE = Path(__file__).parent
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.csv"
in_dir = csv_path.parent
# The FIGURE, by contrast, is written to _regenerated/ by default --
# NEVER the committed example directory, even when reading the committed
# CSVs (pass an explicit second argument to override) -- see
# docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)

with open(csv_path) as f:
    lines = [l for l in f if not l.startswith("#")]
rows = list(csv.DictReader(lines))

by_wl = {}
for r in rows:
    by_wl.setdefault(r["workload"], []).append(r)

WORKLOADS = ["write_4k", "write_128k", "write_2m", "read_4k", "read_128k"]
LABELS = {"write_4k": "WRITE 4 KiB", "write_128k": "WRITE 128 KiB", "write_2m": "WRITE 2 MiB",
          "read_4k": "READ 4 KiB", "read_128k": "READ 128 KiB"}
COLORS = {"write_4k": "#4C72B0", "write_128k": "#55A868", "write_2m": "#C44E52",
          "read_4k": "#8172B2", "read_128k": "#CCB974"}

fig, axes = plt.subplots(1, 2, figsize=(13, 5))

ax = axes[0]
for wl in WORKLOADS:
    rs = sorted(by_wl.get(wl, []), key=lambda r: int(r["n_zones"]))
    if not rs:
        continue
    ns = [int(r["n_zones"]) for r in rs]
    bw = [float(r["bandwidth_bps"]) / 1e6 for r in rs]
    ax.plot(ns, bw, marker="o", label=LABELS[wl], color=COLORS[wl])
ax.set_xscale("log", base=2)
ax.set_xlabel("Active zone count (N)")
ax.set_ylabel("Throughput (MB/s)\nBandwidth = Bytes_Transferred / Lifetime_Seconds")
ax.set_title("Throughput vs. active zone count\n(single-flow, strict host QD=32, drain-inclusive metric)")
ax.legend(fontsize=9)
ax.grid(True, alpha=0.3, which="both")

ax = axes[1]
diag_path = in_dir / "channel_utilization_diagnostic.csv"
if diag_path.exists():
    with open(diag_path) as f:
        diag_rows = list(csv.DictReader(f))
    diag_by_wl = {}
    for r in diag_rows:
        diag_by_wl.setdefault(r["workload"], []).append(r)
    for wl, color in [("write_4k", COLORS["write_4k"]), ("read_4k", COLORS["read_4k"])]:
        rs = sorted(diag_by_wl.get(wl, []), key=lambda r: int(r["n_zones"]))
        if not rs:
            continue
        ns = [int(r["n_zones"]) for r in rs]
        frac = [float(r["fraction_of_time_in_execution_per_chip"]) for r in rs]
        ax.plot(ns, frac, marker="s", label=LABELS[wl], color=color)
ax.set_xscale("log", base=2)
ax.set_ylim(0, 1.05)
ax.set_xlabel("Active zone count (N)")
ax.set_ylabel("Fraction_of_Time_in_Execution\nper engaged chip (full run lifetime)")
ax.set_title("Per-chip execution time: write vs. read\n(flat = genuine overlap; ~1/N = none; NOT a channel-bus measurement)")
ax.legend(fontsize=9)
ax.grid(True, alpha=0.3, which="both")

fig.suptitle("MQSim 2.0 Example 14: Z-LFS Figure 1-inspired throughput sweep (qualitative, not hardware validation)", fontsize=10)
fig.tight_layout()
out_path = out_dir / "throughput_vs_zone_count.png"
fig.savefig(out_path, dpi=130)
print(f"wrote {out_path}")
