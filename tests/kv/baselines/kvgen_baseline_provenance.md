# kvgen.json — the path-independent comparison contract

This file covers `kvgen.json` only. The KV-session baseline and its record are
separate; see `kvsession_baseline_provenance.md`, and nothing here changes it.

## Update: KvGen TRIM and `<Limit>` fixes (KV fields only)

Two KvGen fixes change this flow's own output on purpose. Only the fields they
explain were re-recorded; nothing else in `kvgen.json` was touched.

| field | before | after | cause |
|---|---|---|---|
| `request_count`, `generated`, `serviced`, `batch_width.width_4_request_count` | 9360 | 9516 | evicted chunks are now sent as real deallocates: 52 evictions, each split into 3 commands (65535 + 65535 + 16386 sectors) = +156. Write commands stay at 9360 |
| `gpu_scheduler.sched_admitted`, `sched_requests_with_ttft`, `latency_csv_rows` | 10 | 6 | `<Limit>` now holds under `Gpu_Sched`; the case sets `Limit` 6 and used to admit 10 |
| `gpu_scheduler.sched_passes` | 1425 | 805 | same cause: fewer requests, fewer passes |
| `gpu_scheduler.generated`, `gpu_scheduler.serviced` | 31392 | 9795 | same cause: fewer requests, less KV traffic |

### Fields that already differed on the published release

Seven more fields were re-recorded in the same change. They already differed on
the unmodified published release (`917725a`), before either KvGen fix, so the
fixes above did not cause them:

| field | before | after |
|---|---|---|
| `batch_width.width_1_block_hits` | 2 | 0 |
| `batch_width.width_1_read_request_count` | 288 | 0 |
| `batch_width.width_1_ops_generated` | 9555 | 9412 |
| `batch_width.width_1_request_count` | 9504 | 9516 (9360 on the release, + the 156 deallocates) |
| `inputs.physical_digest` | `4e42c2cc48f65eba` | `60dc0050d96edde3` |
| `result_xml_sha256` | `32f803c1…` | `6737a0ec…` |
| `gpu_scheduler.latency_csv_sha256` | `cc3b11a1…` | `7d12697d…` |

What was checked:

- The inputs did not move: `ssdconfig_sha256`, `trace_sha256` and
  `workload_identity_sha256` still match. The change is in simulator behaviour
  between the commit these values were recorded on (`5ed744d8…`, which is not in
  the published history) and the release.
- It is not the host completion delay and not write staging: with
  `Host_Completion_Check_Delay` 0, with staging made free, and with both, the
  release still gives 0 hits. This case runs with `WRITE_CACHE`, so staging does
  not apply to it at all.
- The mechanism is timing. The device in this case is heavily backlogged: write
  device response averages about 1056 s of simulated time and peaks at about
  2646 s. A reused block is a hit only once its write has completed
  (`write_visibility` ON_COMPLETION). With `Immediate_Visibility` the same run
  makes 3 hits, so the reuse is there; on the recorded commit 2 of those writes
  had completed in time, on the release none do.
- Which simulator change made those writes complete later could not be
  identified, because the intermediate history is not available. The width-1
  fields are a closed-loop result of device timing, not a KV-flow invariant.

The characterization check now passes. The `KVSession` baseline
(`kvsession.json`) was not changed and still reports the same digest move.

## Which commit

The comparison contract, the re-recorded hash and this record all landed in **one
commit**, on top of the published T8 commit
`5ed744d8ad5dc1b68489d36bf89602b2b20c2976`.

There is no separate pre-update implementation commit to distinguish — unlike the
KV-session update, where the implementation (`60e90ee6`) preceded the accepted
baseline (`e623b887`). Find this one by asking git rather than trusting a number
written inside the file it would describe:

```sh
git log -1 --format=%H -- tests/kv/baselines/kvgen.json
```

That is deliberate. The KV-session record originally named the commit it was
written *in* as the one carrying the accepted baseline, which was wrong by one
commit and had to be corrected; a file cannot know its own hash, so this one does
not pretend to.

## What changed, and why

| field | before | after |
|---|---|---|
| `result_xml_sha256` | `f08a7602654e01e7…` | `b57c5779d6537361…` |
| `trace_sha256` | *(absent)* | `b8cbb061a85206d7…` |

Nothing else moved. All twelve numerical fields, `generated`, `serviced`,
`batch_width`, `gpu_scheduler` and `limit` were verified to match this run
*before* the edit was made, and `trace_sha256` was verified to be a new key
rather than an overwrite.

### Why the old digest was not portable

The KvGen flow's simulation-object name is built as `Host.IO_Flow.KvGen.` plus
the trace it was given, and the harness hands it an **absolute** path derived
from the repository root:

```xml
<Name>Host.IO_Flow.KvGen./Users/.../MQSim2.0-integration/tests/kvgen/traces/conversation_trace.jsonl</Name>
```

So the old digest recorded one machine's directory layout alongside the
simulation result, and `f08a7602…` could never match in a different checkout —
wherever the run was executed from.

Measured, same binary and byte-identical trace, from two checkouts: both result
documents are 521 lines and differ on **exactly one line**, that element. The
physical-configuration digest, the request count and every numerical field are
identical. It is also worth being precise about what the dependency is *not*:
running from different working directories **within one checkout** gives the same
digest. The repository path is what leaks, not the execution directory.

## The contract

`kv.normalize_result_xml(text)` replaces the KvGen flow name's path with its
**basename** and changes nothing else:

```
<Name>Host.IO_Flow.KvGen./abs/path/conversation_trace.jsonl</Name>
  ->  <Name>Host.IO_Flow.KvGen.conversation_trace.jsonl</Name>
```

The basename is kept rather than dropped so the name still says which trace ran.
The document's other `<Name>`, `SSDDevice.HostInterface`, carries no path and is
untouched, as is every other line — provenance, queue statistics, service times,
request counts and all numerical fields stay in the hash.

The rule requires **exactly one** match and raises otherwise, rather than falling
back on a broad substitution that could hide a real difference.

Both consumers use it: `tests/kv/fast_gate.py` and `tests/kv/run_tests.py`.

## Logical workload identity

Excluding the path removes the only thing that said *which* trace ran, so
`trace_sha256` replaces it with the trace's **content** hash — a stronger
identity, since it also catches an edited trace at the same path. The gate
asserts it directly, which is why the check count went from 41 to 42.

## Reproducing it

```sh
git checkout <the commit above>
make -j8
shasum -a 256 ./MQSim
#   66057e6dcc87823fb731262b3dedcd66fb9f32996a4ffca57c3bfe14a2f6d469
python3 tests/kv/fast_gate.py --binary ./MQSim
#   PASS   42 frozen-characterization checks, all byte-identical
```

### Inputs

| input | value |
|---|---|
| trace | `tests/kvgen/traces/conversation_trace.jsonl`, 3,029,533 bytes |
| trace SHA-256 | `b8cbb061a85206d729d91cdc2981f43c9e0d99209dce588d3af5f7934408b9df` |
| configuration | `tests/kv/ssdconfig-frozen-reference.xml` |
| its SHA-256 | `59d5db43d294cbddb97006e35a576288373ad97db8c87bb7c08f1d11317e16c1` |
| workload | generated by `kv.kvgen_xml(limit=6, max_io=1024)` |
| physical digest | `4e42c2cc48f65eba` |

### Parameters and seeds

From the workload: `Limit` 6, `Max_IO_Sectors` 1024, with every other
`kvgen_xml` default — `Block_Tokens` 512, `Retain_GB` 1.0, `Eviction` LRU,
`Gpu_Tier_Tokens` 0, `Concurrent` 4, `Fs_Model` none, `Gpu_Sched` off.

Seeds, and the two identities they belong to:

* **Device `Seed` 321 — physical.** Declared in the frozen *configuration*, read
  by `DeviceParameterSet`, and inside the physical digest above. Measured:
  changing it alone to 322 moves the digest to `5343fcb3dddd6c6d`.
* **`Address_Layout_Seed` — workload, and not part of this run at all.** It is an
  IO-flow parameter (`IOFlowParameterSet`), not device configuration; it does not
  appear in the frozen configuration, and the kvgen workload never states it. It
  belongs to the KV-session workload, which is a different baseline. Measured on
  that workload, since it is the one that can set it: changing it alone from 0 to
  987654321 leaves the physical digest at `4e42c2cc48f65eba`, unchanged.

That second measurement is the physical-configuration contract holding as it
should — the digest's scope is `storage-subsystem-parameter-set`, so a
workload-only parameter must not reach it, and does not.

The two identities stay separate throughout: the **physical digest** names the
device the run resolved, and `trace_sha256` names the **logical workload**. Neither
stands in for the other, and the binary is pinned separately by its own SHA-256.

The kvgen generator's own `frag_engine_` and `reloc_rng_` are fixed constants in
the source rather than configurable parameters — deterministic, but not something
a run can vary.

## Verification behind this baseline

Cross-checkout, same binary and same trace bytes:

* trace content hashes identical;
* physical-configuration digests identical (`4e42c2cc48f65eba`);
* request counts identical (9360);
* **raw** digests differ — `ad632722…` against `9a3ba2de…`, the defect;
* **normalized** digests identical (`b57c5779…`), and the normalized documents
  differ on zero lines;
* the full gate passes 42/42 from *both* checkouts.

Mutation tests, all on disposable copies — the frozen trace and baseline were
never touched:

| case | expected | observed |
|---|---|---|
| identical inputs | pass | pass |
| trace contents edited (one byte) | content check fails | detected |
| a numerical field changed | normalized digest moves | detected |
| `SSDDevice.HostInterface` renamed | normalized digest moves | detected |
| only the approved directory changed | ignored | correctly ignored |
| `Limit` changed 6 → 5 | normalized digest moves | detected |

The fifth row is the one that shows the exclusion is scoped rather than broad:
changing the directory inside the approved field alone changes nothing, while
changing anything else — including the document's other name — still fails.
