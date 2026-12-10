#!/usr/bin/env python3
"""PRIMARY figure: regenerate the capacity-proportion sweep from
results.csv and ruh_attribution.csv.

Three panels, one per sequential:random LOGICAL-CAPACITY proportion
(90:10, 50:50, 10:90 -- matching the paper's own Figure 4(b-d) panels and
its own "capacity proportion" caption): WAF vs. cumulative host-written
volume (rHMW), FDP (separated placement) against NoFDP (both producers
unhinted, sharing the device's internal default reclaim-unit handle). The
host-written-byte split between SEQ and RND is held at a constant,
controlled 50:50 in every panel -- only each producer's logical-region
size changes between panels, which is this study's whole point. Each
point is the mean of two seed pairs; the shaded band is the seed-to-seed
range, not a confidence interval (n=2).

A fourth panel shows the per-run RUH attribution of GC page copies at the
largest tested write volume, for both placement conditions at the 10:90
proportion (SEQ's logical region squeezed to 41 pages) -- the direct
physical evidence that FDP and NoFDP produce genuinely different
block-level placement, not merely different configuration labels.

See plot_results_writemix.py / results_writemix.csv for the separate,
preserved SUPPLEMENTARY study (fixed equal footprints, varying write
volume instead of capacity).
"""
import csv
import sys
from collections import defaultdict
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

HERE = Path(__file__).parent
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.csv"
in_dir = csv_path.parent
# Figures are written to _regenerated/ by default -- NEVER the committed
# example directory, even when reading the committed CSVs (pass an
# explicit second argument to override) -- see docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)


def load(path):
    with open(path) as f:
        lines = [l for l in f if not l.startswith("#")]
    return list(csv.DictReader(lines))


rows = load(csv_path)
ruh_rows = load(in_dir / "ruh_attribution.csv")

SPLITS = [0.9, 0.5, 0.1]
SPLIT_LABEL = {
    0.9: "90:10 capacity\n(SEQ region 367p, RND region 41p)",
    0.5: "50:50 capacity\n(SEQ region 204p, RND region 204p)",
    0.1: "10:90 capacity\n(SEQ region 41p, RND region 367p)",
}
COND_COLOR = {"FDP": "#4C72B0", "NoFDP": "#C44E52"}

fig, axes = plt.subplots(1, 4, figsize=(19, 4.3))

for ax, split in zip(axes[:3], SPLITS):
    for cond in ("FDP", "NoFDP"):
        by_total = defaultdict(list)
        for r in rows:
            if float(r["capacity_split_seq"]) == split and r["condition"] == cond:
                by_total[int(r["total_requests"])].append(r)
        totals = sorted(by_total)
        rhmw = [float(by_total[t][0]["rhmw"]) for t in totals]
        waf_mean = [sum(float(x["waf"]) for x in by_total[t]) / len(by_total[t]) for t in totals]
        waf_lo = [min(float(x["waf"]) for x in by_total[t]) for t in totals]
        waf_hi = [max(float(x["waf"]) for x in by_total[t]) for t in totals]
        ax.plot(rhmw, waf_mean, marker="o", label=cond, color=COND_COLOR[cond])
        ax.fill_between(rhmw, waf_lo, waf_hi, alpha=0.2, color=COND_COLOR[cond])
    ax.set_xlabel("Written data volume (x device capacity)")
    ax.set_ylabel("WAF")
    ax.set_title(SPLIT_LABEL[split], fontsize=9)
    ax.grid(True, alpha=0.3)
    ax.legend(fontsize=8)

# Fourth panel: RUH attribution at the largest write volume, 10:90 capacity
# proportion (SEQ squeezed to the smallest, 41-page region).
ax = axes[3]
biggest_total = max(int(r["total_requests"]) for r in ruh_rows)
seed0 = "0"
labels, vals, colors = [], [], []
for cond in ("FDP", "NoFDP"):
    handles = defaultdict(int)
    for r in ruh_rows:
        if (float(r["capacity_split_seq"]) == 0.1 and r["condition"] == cond
                and int(r["total_requests"]) == biggest_total and r["seed_idx"] == seed0):
            handles[r["ruh_handle"]] += int(r["gc_page_copies"])
    for h, c in sorted(handles.items()):
        labels.append(f"{cond}\nRUH {h}")
        vals.append(c)
        colors.append(COND_COLOR[cond])
ax.bar(range(len(vals)), vals, color=colors)
ax.set_xticks(range(len(vals)))
ax.set_xticklabels(labels, fontsize=8)
ax.set_ylabel("GC page copies")
ax.set_title(f"GC copies by RUH, 10:90 capacity, rHMW={biggest_total/1024:.0f}", fontsize=9)
ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0 Example 13 (primary): capacity-proportion sweep at FIXED "
             "50:50 write-volume split (mean of 2 seeds, range shaded)")
fig.tight_layout(rect=(0, 0, 1, 0.92))
out_path = out_dir / "waf_vs_capacity_proportion.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
