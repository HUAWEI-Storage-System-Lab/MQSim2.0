# The execution-provenance contract

`execution_record.py` runs the simulator once and records what actually
happened. It is one function and one small JSON record — not an experiment
framework, a manifest schema, or an orchestration layer.

T9d-1 and T9d-1b bind a frozen baseline to the input **bytes** behind it. This
covers the other half: which executable ran, with which arguments, and whether
the artifacts read afterwards belong to *that* run.

## The hazard, measured

Run the simulator in a directory, then run a failing workload in the **same**
directory. The second run exits non-zero and writes nothing — and the first
run's `workload_scenario_1.xml` is still there, byte-identical. A reader that
globs for a result filename is handed the earlier run's output with nothing to
say it is stale.

That is reproduced by a real subprocess in
`tests/storage/test_t9d_execution_provenance.py` (case C), which then shows the
contract refusing it.

## What the contract requires

In this order, because the order is the point:

1. the caller's stated input identity is checked against what it verified, so
   a result cannot be produced under one set of inputs and attributed to
   another;
2. the binary is resolved, checked (exists, is a file, is executable) and
   **hashed before launch**, and the same resolved path is what runs;
3. the directory is new and provably holds no result document;
4. the simulator runs;
5. a non-zero exit fails before anything is parsed;
6. the result is read from its **exact** expected path —
   `<workload stem>_scenario_<n>.xml`, which the simulator derives
   deterministically (`main.cpp:396`) — never from a glob that takes whatever
   sorts first;
7. every artifact the caller declared necessary must exist;
8. the physical digest is read from that document and, when the caller gives an
   expectation, must match;
9. the binary is hashed **again**, so one swapped mid-run is reported rather
   than silently attributed;
10. only then may the caller finalize a status.

## The five identities stay separate

They are never merged into one opaque hash:

| | |
|---|---|
| implementation | `git_commit`, `binary_path`, `binary_sha256`, `binary_sha256_after_run` |
| inputs | configuration hash, workload identity, trace hashes, seeds |
| invocation | `argv`, working directory, expected result, required artifacts |
| observed | `return_code`, `physical_digest`, each output's path and SHA-256 |
| verification | `status` |

`binary_path`, `working_directory` and artifact paths are execution metadata.
They must never leak into the path-independent logical workload identity — that
is what T9d-1 established and what keeps a baseline portable across checkouts.

## The binary hash is provenance, not an expectation

Ordinary characterization accepts any binary and records which one ran: a future
correct MQSim must stay eligible without a baseline edit. Strict reproduction
passes `expected_binary_sha256` and is refused **before launch** on a mismatch.

## Status

`accepted` is the only passing outcome. The others name the stage that refused:
`input-verification-failed`, `binary-verification-failed`, `invocation-failed`,
`artifact-missing`, `artifact-integrity-failed`, `physical-config-mismatch`,
`characterization-mismatch`, `semantic-regression-failed`.

A correct run that fails its numerical baseline keeps its artifacts and is
useful for diagnosis, but its status stays `characterization-mismatch`. It is
never labelled accepted, and nothing here rebaselines in response to a failure —
the two known mismatches (`kvgen.gpu_scheduler.latency_csv_sha256` and MoE
`two_layers.steps_csv_sha256`) must keep failing honestly.

## The record

Written as `execution_record.json` beside the run's artifacts, via a temporary
file and `os.replace`, so an interrupted write cannot appear complete. The
result payload and stdout are dropped: a record is provenance, not a second copy
of the results. `verify_record()` re-checks it against the artifacts still on
disk.

## Portable expectations versus execution-specific paths

A frozen expectation must not depend on where the repository happens to sit. An
*execution* may, and legitimately does.

| may carry an absolute path | must not |
|---|---|
| workload XML used for a run | any artifact a frozen output hash is computed from |
| `<Trace>` / `<File_Path>` inputs | any value a portability claim rests on |
| `binary_path`, `working_directory`, output locations | |
| unfrozen diagnostic result fields | |

**MoE names its traces absolutely, and that is intentional.** The simulator opens
the path verbatim (`moe_trace_loader.cpp:170`) against the process working
directory, which the execution contract sets to an isolated temporary directory —
so a relative name would not find a committed repo fixture. The absolute form is
also what lets `workload_identity()` hash the trace from any working directory;
making it relative would break identity computation whenever a suite runs from
outside the repo, which T9b and T9c-2 deliberately do.

A consequence: the MoE result document's flow name contains that absolute path.
That is accepted, because **no MoE baseline hashes the result document** — its
expectations are result-XML *fields*, plus `steps_csv_sha256` (the raw
`steps.csv`) and `fetch_identity_sha256` (selected fields of `fetches.csv`).
Neither source carries the checkout root. `tests/moe/test_runner_execution.py`
asserts this, and refuses an output-hash field it has not classified — so adding
a frozen hash of the path-bearing result document is caught rather than
silently accepted.

**TraceBased replay is the other way round.** Its trace is produced *into* the
execution directory, so the fixture names it relatively (`cap.trace`), and
`tests/storage/test_t9_capture_replay.py` checks both that the name is relative and that
it resolves to the bytes that capture produced. This is a fixture contract, not
a restriction on TraceBased workloads generally — an absolute `File_Path`
remains valid.

Reproducibility therefore rests on three separate things: verified input
identities, deterministic semantic results, and portable expected artifact
identities. Raw result documents are not among them.

## A limitation worth knowing

In a checkout without Git metadata — a `git archive` export, for instance —
`git_commit` is empty. The helper checks git's return code and records `""`
rather than a wrong value, and the executable is still identified by its
SHA-256; but the record cannot then prove its own commit.

## Current coverage

Exercised end to end for five representative workflows — KvGen, KV session, MoE,
capture → replay, and multi-slot KV session.

`tests/kv/fast_gate.py`, `tests/kv/run_tests.py` and `tests/moe/run_tests.py`
are **not** routed through this helper yet. Their remaining gaps are listed in
the T9d-2 report; the largest is that `fast_gate.py` never inspects the
subprocess return code at all.
