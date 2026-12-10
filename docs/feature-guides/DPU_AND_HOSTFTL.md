# DPU/HostFTL Compute Model Feature Guide

This guide describes the DPU-side compute-contention model shared by
Split-FTL and JBOF: what it models, how to configure it, and the
correctness properties it has evidence for. It is written for someone
configuring and running MQSim, not for someone modifying its source.

## What this models

A configurable, finite-capacity model for the DPU's own HostFTL compute
stage — the page-decomposition bookkeeping and placement-policy resolution
work a DPU does before a host request's fragments reach the backend SSDs —
independent of backend/NAND/transport capacity. With the model engaged, a
fragment waits for a free DPU core before dispatch, exactly as it would
wait for a free hardware compute lane on a real DPU.

## Execution model

Nonpreemptive, N-identical-parallel-core, soonest-free-server scheduling,
applied **per fragment**, upstream of backend dispatch:

```
start  = max(now, core_next_free[soonest_free_core])
finish = start + DPU_Processing_Time_Per_Fragment_ns
core_next_free[soonest_free_core] = finish
dispatch fragment to backend at `finish`
```

Soonest-free-server selection is optimal for N identical machines with
equal job durations (every fragment costs the same flat duration) — not an
invented heuristic. Fragments of the same host request are assigned to
cores in sequence (array order), naturally queueing behind each other
across the N cores exactly as same-instant arrivals to a multi-server
queue would.

**Why per-fragment, not per-host-request**: a multi-page host request does
proportionally more split/placement work; charging compute once per
logical page the policy actually resolves is the more direct, literal
correspondence to what the code being timed actually does.

**Why upstream of backend dispatch, not downstream**: the DPU's own
request-dispatch loop depends on every fragment of one request being
dispatched before any of them can race a backend completion. Charging
compute time to the delay before dispatch, rather than to anything after
it, means that once a fragment is dispatched it proceeds through the
backend exactly as it did before this model existed — preserving the
existing backend-scaling throughput properties unchanged.

**Why a flat per-operation duration, not size-scaled**: no measured,
attributable-to-this-operation byte-rate constant exists in this codebase
to scale by. A flat duration is the minimal, directly-computed model that
avoids fabricating an unmeasured hardware latency constant.

## Configuration parameters

Both live in `DPU_Parameter_Set` (not `Device_Parameter_Set`):

| Parameter | Default | Effect |
|---|---|---|
| `DPU_Core_Count` | `0` | `0` disables the model entirely — every fragment dispatches at the instant it is built, byte-identical to a configuration that never mentions this parameter. A nonzero value engages the model. |
| `DPU_Processing_Time_Per_Fragment_ns` | `0` | Flat per-fragment compute duration. Has no observable effect while `DPU_Core_Count==0`. |

## Resource and queueing semantics

- N cores, each a single independent nonpreemptive server (no SMT/sharing
  within a core).
- Core assignment is soonest-free, recomputed per fragment, not static
  round-robin — round-robin would not correctly model queueing when one
  core is still busy from an earlier, unrelated request.
- No separate admission/backpressure gate for the compute stage itself: a
  fragment always gets admitted and scheduled; it only waits for a core, it
  is never rejected. Backend-side admission (queue depth, command IDs) is
  unchanged, downstream, and unaffected.
- No priority distinction between fragments of different host requests at
  the core-assignment stage (first-come-first-served per core).

## Request lifecycle

Host request arrives → split into fragments, each resolving its own
destination → with `DPU_Core_Count==0`, dispatch immediately (identical to
a configuration without the model); with `DPU_Core_Count>0`, reserve the
soonest-free core, schedule a compute-finished event at the computed finish
time, then dispatch when it fires → backend transport/NAND (unchanged) →
per-fragment completion → parent host completion on the last fragment.

## Correctness invariants

1. A fragment is dispatched to the backend exactly once.
2. Each core's own next-free time is monotonically nondecreasing over the
   life of one DPU engine.
3. No fragment's computed start time is ever before the current simulation
   time at the moment it was reserved.
4. The `Fragments_Queued_For_Core` statistic only increments when a
   fragment's assigned core was genuinely still busy at reservation time —
   it reflects real queueing, not merely a nonzero processing duration.
5. `DPU_Core_Count==0` leaves the compute-delay code path unreached
   entirely, guaranteeing byte-identical behavior to omitting the
   parameter.

## Statistics

`Fragments_Queued_For_Core` (per DPU engine) reports how many fragments
found their assigned core still busy at reservation time — the direct,
observable signature of compute-side queueing, as distinct from
backend-side queueing.

## Known caveat: an independent backend-side serialization effect

An additive, ~6μs-scale serialization effect exists between
near-simultaneous requests sharing backend NAND/transport resources. It is
present identically even with a single DPU core (where only one core
exists to serialize anything), which confirms it is **not**
DPU-core-count-dependent — it is a backend/transport characteristic, not a
property of this compute model. Do not attribute this ~6μs floor to the
DPU compute model when interpreting throughput results; see
`docs/FEATURES.md` §10 and `examples/08-splitftl-jbof/README.md` for where
this floor is visible in a runnable comparison.

## Scope

Shared by Split-FTL and JBOF (same engine, same configuration surface).
`JBOF` and `SplitFTLSimple` have been confirmed to engage the model
identically for the same core-count/request-timing scenario. No
performance validation against real DPU hardware figures exists for this
model; see `docs/FEATURES.md` §10 for the model-fidelity statement that
applies to every feature in this document set.
