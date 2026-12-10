# Example 9 — KV-Cache Workload

**Experimental** — part of ongoing AI-workload modeling research, not part
of MQSim 2.0's qualified core feature set. Validation is incomplete and
modeling assumptions and interfaces may change.

See [`../EXPERIMENT_METHODOLOGY.md`](../EXPERIMENT_METHODOLOGY.md) for how a
result is produced, units, and conventions shared by every example here.

## Research question and mechanism

LLM inference serving can cache previously computed key-value (KV)
attention state on fast storage, so a new request sharing a prompt prefix
with an earlier one reads that state back instead of recomputing it. This
example asks how much of that reuse opportunity a real trace presents, and
whether a bounded KV cache with LRU eviction correctly serves hits when
reuse is actually present.

MQSim's KV-cache generator (`IOFlowKvGen`, `src/host/IOFlows/`) divides
each request's context into fixed-size blocks and, for each block, either
finds it resident (a hit, served by a read) or writes it for the first
time (a miss). It exercises FDP placement and the one-shot QLC program
timing model other examples also use.

## Experimental setup

Requests come from a MOONCAKE-format trace
(`tests/kvgen/traces/conversation_trace.jsonl`); each line records input/
output token counts and the content-block hash IDs the request's context
is built from, with two requests sharing a hash ID sharing that portion
of context. The trace was generated with `Block_Tokens=512` baked into its
hash IDs — the generator's configuration has to match how the trace itself
divides content into blocks, or it misinterprets the trace (see "The
negative control" below).

`run_experiment.sh` replays progressively more of the trace
(`Limit` = 5, 10, 20 requests) into `results.csv`, then runs one additional,
separately-configured case (below) into `reuse_case.csv`. A `Limit=40`
(full-trace) point was tried and dropped: its running time grew much
faster than trace length, and `tests/kv/run_tests.py` already exercises
the full trace for its own purposes.

## Results and technical interpretation

Each row reports counters read directly from MQSim's result document:

| Field | What it counts |
|---|---|
| `block_refs` | Every lookup for a block, whether or not found |
| `block_hits` | Lookups that found the block already cached |
| `blocks_written` | Blocks written for the first time or re-written after eviction |
| `blocks_evicted` | Blocks the LRU policy removed to make room |
| `complete_write_applied` / `complete_write_stale` | Writes that completed normally vs. ones whose block was evicted/replaced before the write physically landed |

![KV-cache sweep](kv_cache_sweep.png)

Both scripts verify two invariants directly at every sweep point: generated
operations equal submitted + trimmed + pending, and every write is
accounted for as applied or stale.

**Zero hits across all three swept depths.** Every block reference in this
window is served by a write, not a cache read. Most of this is simply
content never seen before in the replayed window — but the trace's shared
prompt-prefix block is referenced again by every request after the first,
and none of those repeat references hit either. Re-running the same trace
at a retention budget large enough to force `Blocks_Evicted=0` still shows
zero hits on that repeat reference, with `Miss_Never_Completed` nonzero
rather than `Miss_Absent` — so eviction is not the mechanism. Reading
`resolveHitDepth` (`src/kvgen/workload.cpp`) shows the actual gate: under
this generator's default `WriteVisibility::ON_COMPLETION`, a block only
counts as a hit once its own earlier write reaches a recognized completion,
and this repeat reference's earlier write never does, for a reason not
traced further here (see Limitations). This is specific to this trace,
retention budget, and replay depth — a larger cache alone does not change
it, as just shown.

### A positive-reuse case

To demonstrate hits actually occurring, this trace's own first repeat
reference (request 10, the first request after request 0 to reference the
shared-prefix block again) is replayed with two existing KvGen parameters
changed from the sweep's defaults: `Retain_GB=64.0` (nothing this small an
11-request slice ever writes gets evicted) and `Immediate_Visibility=true`
(this generator's existing `WriteVisibility::IMMEDIATE` mode, which
bypasses the `ON_COMPLETION` gate identified above). No new framework code
— `Limit=11` plus these two existing configuration values, same trace and
`ssdconfig.xml`.

| | Value |
|---|---:|
| `Block_Refs` | 255 |
| `Block_Hits` | **10** |
| `Blocks_Written` | 234 |
| `Blocks_Evicted` | 0 |
| `Read_Request_Count` | 1,440 |
| `Miss_Absent` | 11 |
| `Miss_Never_Completed` | 0 |
| `Miss_Unreadable` | 0 |
| `CompleteWrite_Stale` | 0 |

This verifies four properties together: **nonzero hits** —
`Block_Hits=10`, matching the trace's 10 repeat references to the
shared-prefix block across requests 1–10 (request 0's own reference is
necessarily a miss); **a real storage read on each hit** —
`Read_Request_Count=1,440 > 0`, not host-memory-only bookkeeping;
**correct identity and completion accounting** — `Miss_Never_Completed=0`
and `Miss_Unreadable=0` confirm these are genuine identity matches on
completed writes, and `Block_Refs=255`/`Miss_Absent=11` (one
first-reference miss per request) accounts for every reference;
**consistent residency/eviction accounting** — `Blocks_Evicted=0` and
`CompleteWrite_Stale=0`, consistent with the generous `Retain_GB=64.0`.
`run_experiment.sh` asserts all four checks against the simulator's own
output before writing `reuse_case.csv`, failing if any does not hold.

### The negative control

Pointing the generator at the same trace with `Block_Tokens=16` (a block
size this trace was not generated with) is rejected outright, before any
simulation runs:

```
ERROR: ... the KV generator refused this configuration:
TraceLoader: .../conversation_trace.jsonl:1 has 14 hash_ids but
ceil(6758/16) = 423. Wrong Block_Tokens for this trace?
```

A mismatched block size would silently misinterpret the trace's own
addressing; MQSim refuses rather than producing a result from a
misconfigured run. This check uses a disposable temporary configuration
and never touches this example's committed files.

## Reproduction instructions

From a clean checkout, **from this example's own directory**
(`examples/09-kv-cache/`) — not the repository root:

```
$ cd examples/09-kv-cache
$ ../../MQSim -i ssdconfig.xml -w workload.xml
```

`workload.xml`'s `<Trace>` is the relative path
`../../tests/kvgen/traces/conversation_trace.jsonl`, resolved relative to
MQSim's working directory at invocation, not the workload file's own
directory — run from this example's directory as shown, or edit `<Trace>`
to an absolute path if you move the example. A successful run services
every request it generates: **8,064 requests generated, 8,064 serviced**,
none outstanding. This writes `workload_scenario_1.xml` into the example's
own directory (not tracked by git).

To reproduce the measurements and figure:

```
$ ./run_experiment.sh /path/to/MQSim
$ python3 plot_results.py _regenerated/results.csv
```

Both scripts locate the repository and trace relative to their own path,
take the MQSim binary as an argument, and stop immediately on a simulator
error, any stderr output, or a failed accounting check. Binary, trace, and
config-file hashes are written as comment lines at the top of
`results.csv`. The same invocation also runs the positive-reuse case
(`workload_reuse_template.xml`) and writes `_regenerated/reuse_case.csv`,
asserting the four properties above before writing it.

- `./MQSim` SHA-256: `add620aece13dc841d3b1b3cfedf64649d813acf4ea3543d3e3720241a5d74a8`
- Simulation results only; no physical storage device, GPU, or inference
  system was involved.

## Modeling assumptions and limitations

This capability is experimental (see the banner above): its validation is
incomplete and its modeling assumptions and interfaces may change.

- **`Miss_Never_Completed` is not root-caused further here.** This is
  confirmed not to be eviction, not a trace-content issue, and not specific
  to `Retain_GB`; `Immediate_Visibility=true` sidesteps it, but why this
  specific repeat reference's earlier write never reaches a recognized
  completion under `ON_COMPLETION` is not traced into the generator's
  write-completion tracking. `Immediate_Visibility=true` is a legitimate,
  already-supported configuration choice in its own right, not merely a
  workaround.
- The zero-hit result is a property of this specific trace, retention
  budget, and replay depth — not a general statement about MQSim's
  KV-cache model or about LLM-serving caches generally.
- Some regression-suite result-document hashes shifted after unrelated
  correctness fixes changed exact output bytes without changing reported
  values; this does not affect this example. A separate, unrelated
  regression fixture reports zero restore reads where some are expected,
  for a reason not yet root-caused, unrelated to FDP, Split-FTL, or this
  example. Both tracked in `docs/SUPPORT_AND_LIMITATIONS.md` (items 2–3).
