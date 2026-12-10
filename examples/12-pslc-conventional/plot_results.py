#!/usr/bin/env python3
"""Regenerate the write-volume sweep figure from results.csv.

Left panel: the conventional hybrid pSLC/TLC write breakdown -- a stacked
bar of host writes serviced by the pSLC cache ("pSLC writes"), fold-back
migration page-copies ("fold-back"), and host writes that bypassed the
cache directly to native capacity ("native bypass"), across the write-volume
sweep. This is MQSim's own analogue of the write-routing behavior IPS
Figure 5(a) depicts for its conventional baseline (see README.md).

Right panel: an internal write-overhead ratio, not a conventional
device-level write-amplification factor --
Issued_GC_Flash_Program_Transaction / Issued_UserIO_Flash_Program_Transaction.
Issued_GC_Flash_Program_Transaction counts any program transaction tagged
Transaction_Source_Type::GC_WL, a tag conventional block-level GC, wear-
leveling, and pSLC fold-back migration all share; it equals the fold-back
page-copy count here only because Total_GC_Executions=0 and
Total_WL_Executions=0 in every run (both checked directly by
run_experiment.sh, not assumed), leaving fold-back as the only source of
GC_WL-tagged work. See README.md for the full explanation and for why this
is not the same quantity as total device WAF.

Bars/points are per-seed means (seed-to-seed range shown as error bars,
n=2 seeds/point). This is explicitly NOT a reproduction of IPS's own
in-place-switching result -- see README.md's scoping constraint.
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
# Figures are written to _regenerated/ by default -- NEVER the committed
# example directory, even when reading the committed CSV (pass an
# explicit second argument to override) -- see docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)


def load_rows(path):
    with open(path) as f:
        lines = [l for l in f if not l.startswith("#")]
    return list(csv.DictReader(lines))


rows = load_rows(csv_path)
volumes = sorted({int(r["write_volume_requests"]) for r in rows})
by_volume = defaultdict(list)
for r in rows:
    by_volume[int(r["write_volume_requests"])].append(r)


def mean(vals):
    return sum(vals) / len(vals)


def series(field, cast=float):
    means, lo, hi = [], [], []
    for v in volumes:
        vals = [cast(r[field]) for r in by_volume[v]]
        m = mean(vals)
        means.append(m)
        lo.append(m - min(vals))
        hi.append(max(vals) - m)
    return means, [lo, hi]


host_m, host_err = series("pslc_host_writes")
migr_m, migr_err = series("foldback_pages_written")
bypass_m, bypass_err = series("pslc_native_bypass_writes")

overhead_ratio, overhead_err = [], [[], []]
for v in volumes:
    vals = [float(r["issued_gc_flash_program_transaction"]) / float(r["issued_userio_flash_program_transaction"])
            for r in by_volume[v]]
    m = mean(vals)
    overhead_ratio.append(m)
    overhead_err[0].append(m - min(vals))
    overhead_err[1].append(max(vals) - m)

COLOR_SLC = "#4C72B0"
COLOR_MIGR = "#8172B2"
COLOR_TLC = "#C44E52"
COLOR_OVERHEAD = "#55A868"

fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))

ax = axes[0]
x = range(len(volumes))
width = 0.6
ax.bar(x, host_m, width, label="pSLC-cache writes", color=COLOR_SLC, yerr=host_err, capsize=3)
ax.bar(x, migr_m, width, bottom=host_m, label="Fold-back migration (page copies)", color=COLOR_MIGR, yerr=migr_err, capsize=3)
bottom2 = [h + m for h, m in zip(host_m, migr_m)]
ax.bar(x, bypass_m, width, bottom=bottom2, label="Native-bypass writes", color=COLOR_TLC, yerr=bypass_err, capsize=3)
ax.set_xticks(list(x))
ax.set_xticklabels([str(v) for v in volumes])
ax.set_xlabel("Write volume, this run (host requests generated)")
ax.set_ylabel("Page-program operations (count)")
ax.set_title("Conventional hybrid pSLC/native write breakdown\n(MQSim analogue of IPS Fig. 5(a), conventional baseline only)")
ax.legend(fontsize=8, loc="upper left")
ax.grid(True, axis="y", alpha=0.3)

ax = axes[1]
ax.bar(x, overhead_ratio, width, color=COLOR_OVERHEAD, yerr=overhead_err, capsize=3)
ax.set_xticks(list(x))
ax.set_xticklabels([str(v) for v in volumes])
ax.set_xlabel("Write volume, this run (host requests generated)")
ax.set_ylabel("Issued_GC_Flash_Program_Transaction /\nIssued_UserIO_Flash_Program_Transaction")
ax.set_title("Fold-back physical program-command overhead\n(extra NAND programs per host-write program transaction)")
ax.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0 Example 12: conventional pSLC write-volume sweep\n"
             "(seed-to-seed range shown as error bars, n=2 seeds/point; CONVENTIONAL BASELINE ONLY -- see README.md)",
             fontsize=9)
fig.tight_layout(rect=(0, 0, 1, 0.92))
out_path = out_dir / "pslc_writebreakdown_overhead.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
