# The input-identity contract

A frozen baseline used to record only what came *out* of a run. Nothing in it
said which bytes went *in*. A changed configuration or a quietly edited trace
showed up only if it happened to move a number, and an input change that moved
no number was invisible.

T9d-1 binds each frozen expectation to the inputs that produced it. This file
covers all three baselines — `tests/kv/baselines/kvgen.json`,
`tests/kv/baselines/kvsession.json` and `tests/moe/baselines/moe.json`.

## What is recorded

Every baseline gains one additive `inputs` block. Nothing existing was changed:
no numerical expectation, no output hash, no request count, no workload
parameter, no seed. KvGen's `trace_sha256` stays where T9a put it, at the top
level, and is still checked there.

| field | meaning |
|---|---|
| `ssdconfig_sha256` | content of the SSD configuration the case ran against |
| `workload_identity_sha256` | the path-independent workload identity, below |
| `physical_digest` | the **effective** digest, read from the run's own output |
| `trace_sha256` | content of each external input trace (MoE: per trace file) |
| `case_trace` | which trace each MoE baseline case was produced from |

The three baselines are deliberately not forced into one shape. KV-session is
generated and reads no external trace, so it records none. MoE covers five cases
over four distinct traces, so it binds each case to its own.

## Why a workload *identity* and not a hash of the workload XML

The generated KvGen and MoE workloads name their trace by **absolute path**, so
the raw document differs between two checkouts of the same commit. Measured: the
kvgen workload hashes `f2e93dd2…` in one checkout and `7dfff9a9…` in another.
Freezing that would pin the baseline to one machine's directory layout — the
defect T9a removed from the kvgen result hash.

So exactly one substitution is made:

```
<Trace>/abs/path/conversation_trace.jsonl</Trace>
  ->  <Trace>b8cbb061a85206d7…</Trace>      (that trace's own content hash)
```

Nothing else changes. Every workload parameter, the flow type, the seeds and the
placement, cache and scheduling settings stay in the identity verbatim. What
leaves is the directory, which says only where the repository happens to live.

The trace is not *dropped* from the identity — it is represented by something
stronger than its path. An edited trace at an unchanged path changes the
identity, which a path-based identity could never catch. A workload with no
`<Trace>` — the KV session is generated, not replayed — is already
path-independent and passes through untouched.

A workload naming a trace that does not exist raises rather than hashing the
path string, so a missing input fails instead of quietly producing an identity.

## Physical versus workload identity

`PhysicalConfigDigest` names the storage subsystem, not the experiment. It is
**read from the simulator's output**, never recomputed by hashing the SSD XML:
the digest resolves `Backend_Queue_Depth`'s zero sentinel through the subsystem
builder's own rule, so hashing the raw document would give a different answer for
the same device.

The device `Seed` is inside it. `Address_Layout_Seed` is not — it is a workload
parameter, and `tests/storage/test_t9c_kv_session_semantics.py` (T9c-2) asserts
the digest is unchanged when only that seed moves.
All three baselines currently share the frozen reference configuration and so
share the digest `60dc0050d96edde3` (earlier `4e42c2cc48f65eba`; the value moves whenever a
serialized device parameter is added, even for an unchanged configuration file).

## Order of checking

The consumers verify identity *before* believing a result:

1. resolve the effective input set;
2. verify every material input's content hash;
3. run the experiment;
4. read `PhysicalConfigDigest` from the result document;
5. verify it against the baseline;
6. run the existing numerical and artifact comparisons.

Failures are reported per category — SSD configuration content, input trace
content, workload identity, `PhysicalConfigDigest` — so a mismatch says *which*
input moved rather than only that the run no longer matches. An input mismatch
is a failure even when the numbers happen to agree.

## Inputs deliberately not recorded

No store-order hash appears for MoE: no case in that suite sets `<Store_Order>`,
and inventing an identity for an unused input would assert nothing. If a case
ever uses one, the block gains `store_order_sha256` and the corresponding
negative control becomes real.

`moe_tiny.jsonl` and `moe_lru.jsonl` are byte-identical today, so they record the
same hash. That duplication is a property of the fixtures, not an error; it is
recorded rather than hidden, and it is visible now only because the hashes exist.

## The binary

The binary's SHA-256 is reported by every harness but is **not** frozen in any
baseline. Pinning it would force a baseline change for every legitimate
simulator revision, which is the opposite of what a characterization oracle is
for. Execution-level binary provenance belongs to T9d-2.

## Negative controls

`tests/kv/test_input_identity.py` proves the records can fail: a one-byte change
to the configuration, to a KvGen trace and to a MoE trace; a changed workload
parameter; a changed address-layout seed; a different trace named; a trace edited
in place at an unchanged path; a configuration with a different effective digest;
and a missing input. It also checks the portable direction — the same bytes under
a different path keep their identity — and runs no simulation for the mutations,
because every one of them is caught at the hash boundary before a run would
start.

## Reproducing the recorded values

```sh
python3 tests/kv/fast_gate.py --binary ./MQSim      # 52 checks, inputs included
python3 tests/kv/test_input_identity.py --binary ./MQSim
```
