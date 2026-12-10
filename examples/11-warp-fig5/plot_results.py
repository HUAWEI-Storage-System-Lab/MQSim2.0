#!/usr/bin/env python3
"""Regenerate the quick-demo figure from results.csv and ruh_attribution.csv.

Left panel: WAF for each placement condition at the two tested M values --
the same quantity, same formula, and (at M=1) the same exact values as the
128-block reference-seed curve (see
reference_campaign/warp_figure5_analog_compact.png for the full 11-point,
multi-seed figure this quick run is a two-point, single-seed sample of).

Right panel: GC page copies attributed to each reclaim-unit handle (RUH) at
M=6, grouped by condition -- the direct, physical evidence that the three
conditions actually produced different placement behavior, not just
different labels.
"""
import csv
import sys
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

COND_ORDER = ["A_warp_nofdp", "B_mixedfdp", "C_fdp"]
COND_COLOR = {"A_warp_nofdp": "#D55E00", "B_mixedfdp": "#0072B2", "C_fdp": "#009E73"}

HERE = Path(__file__).parent
# A regenerated results.csv is always accompanied by its own
# ruh_attribution.csv written alongside it by the same run_matrix.py
# invocation (see run_matrix.py) -- so the companion file is looked up
# next to whichever results.csv was actually given (in_dir), not
# hardcoded to this directory.
csv_path = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "results.csv"
in_dir = csv_path.parent
# The FIGURE, by contrast, is written to _regenerated/ by default --
# NEVER the committed example directory, even when reading the committed
# CSVs (pass an explicit second argument to override) -- see
# docs/EXAMPLE_VERIFICATION.md.
out_dir = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "_regenerated"
out_dir.mkdir(parents=True, exist_ok=True)


def load(path):
    with open(path) as f:
        return list(csv.DictReader(f))


results = load(csv_path)
ruh = load(in_dir / "ruh_attribution.csv")

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10, 4.2))

for cond in COND_ORDER:
    rows = sorted([r for r in results if r["condition"] == cond], key=lambda r: float(r["M"]))
    xs = [float(r["M"]) for r in rows]
    ys = [float(r["waf"]) for r in rows]
    ax1.plot(xs, ys, marker="o", color=COND_COLOR[cond], label=rows[0]["condition_label"])
ax1.set_xlabel("M (overwrite multiple)")
ax1.set_ylabel("WAF (cumulative)")
ax1.set_title("Quick demo: WAF\n(128 blocks/plane, 1 seed)")
ax1.legend(fontsize=8)
ax1.grid(True, alpha=0.3)

m6 = [r for r in ruh if r["M"] == "6"]
handles = sorted(set(int(r["ruh_handle"]) for r in m6))
width = 0.8 / max(len(COND_ORDER), 1)
for i, cond in enumerate(COND_ORDER):
    label = next(r["condition_label"] for r in results if r["condition"] == cond)
    vals = []
    for h in handles:
        match = [r for r in m6 if r["condition"] == cond and int(r["ruh_handle"]) == h]
        vals.append(int(match[0]["gc_page_copies"]) if match else 0)
    xs = [j + i * width for j in range(len(handles))]
    ax2.bar(xs, vals, width=width, color=COND_COLOR[cond], label=label)
ax2.set_xticks([j + width for j in range(len(handles))])
ax2.set_xticklabels([f"RUH {h}" for h in handles])
ax2.set_xlabel("Reclaim-unit handle actually used for a GC copy")
ax2.set_ylabel("GC page copies (M=6)")
ax2.set_title("Quick demo: placement is physical,\nnot just a config label")
ax2.legend(fontsize=8)
ax2.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0 Example 11: WARP Figure 5 quick demonstration")
fig.tight_layout()
out_path = out_dir / "quick_demo.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
