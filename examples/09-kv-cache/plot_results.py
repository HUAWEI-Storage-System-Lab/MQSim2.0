#!/usr/bin/env python3
"""Regenerate the trace-replay-depth sweep figure from results.csv.

Two panels, both from fields read directly from MQSim's own KvGen result
XML (src/host/IOFlows/IOFlowKvGen.cpp's ReportResultsInXML) -- nothing here
is derived or invented:

  Left:  block-lifecycle accounting (Block_Refs, Block_Hits, Blocks_Written,
         Blocks_Evicted) -- shows whether, and how much, the KV radix-cache
         actually reuses previously-written blocks as more of the trace is
         replayed, versus treating every reference as a compulsory miss.
  Right: write-completion breakdown (CompleteWrite_Applied vs
         CompleteWrite_Stale) -- CompleteWrite_Applied + CompleteWrite_Stale
         equals Write_Request_Count exactly at every sweep point (a real
         accounting identity, not a coincidence); a stale completion names a
         write generation the block has already replaced before the physical
         write landed, which rises relative to applied writes as eviction
         churn increases.
"""
import csv
import sys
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
limit = [int(r["limit"]) for r in rows]
block_refs = [int(r["block_refs"]) for r in rows]
block_hits = [int(r["block_hits"]) for r in rows]
blocks_written = [int(r["blocks_written"]) for r in rows]
blocks_evicted = [int(r["blocks_evicted"]) for r in rows]
cw_applied = [int(r["complete_write_applied"]) for r in rows]
cw_stale = [int(r["complete_write_stale"]) for r in rows]
write_count = [int(r["write_request_count"]) for r in rows]

# Accounting identity check, asserted here too (not just in run_experiment.sh):
for a, s, w, l in zip(cw_applied, cw_stale, write_count, limit):
    assert a + s == w, f"CompleteWrite_Applied+Stale ({a}+{s}) != Write_Request_Count ({w}) at Limit={l}"

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(11, 4.5))

ax1.plot(limit, block_refs, marker="o", label="Block_Refs (total references)")
ax1.plot(limit, block_hits, marker="s", label="Block_Hits (reused, no re-write)")
ax1.plot(limit, blocks_written, marker="^", label="Blocks_Written (new/overwritten)")
ax1.plot(limit, blocks_evicted, marker="d", label="Blocks_Evicted (LRU eviction)")
ax1.set_xlabel("Limit (trace steps replayed)")
ax1.set_ylabel("Count")
ax1.set_title("KV radix-cache block lifecycle")
ax1.legend(fontsize=8)
ax1.grid(True, alpha=0.3)

ax2.bar([x - 0.2 for x in range(len(limit))], cw_applied, width=0.4, label="CompleteWrite_Applied")
ax2.bar([x + 0.2 for x in range(len(limit))], cw_stale, width=0.4, label="CompleteWrite_Stale")
ax2.set_xticks(range(len(limit)))
ax2.set_xticklabels([str(l) for l in limit])
ax2.set_xlabel("Limit (trace steps replayed)")
ax2.set_ylabel("Physical write completions")
ax2.set_title("Write-completion breakdown\n(Applied + Stale = Write_Request_Count, exactly)")
ax2.legend(fontsize=8)
ax2.grid(True, axis="y", alpha=0.3)

fig.suptitle("MQSim 2.0 Example 9: KV-cache trace-replay-depth sweep (MOONCAKE conversation trace)")
fig.tight_layout()
out_path = out_dir / "kv_cache_sweep.png"
fig.savefig(out_path, dpi=120)
print(f"wrote {out_path}")
