# Contributing to MQSim 2.0

## Build prerequisites

A C++17 compiler (built and qualified with `g++`,
`-std=c++17 -Wall -Wextra -Wpedantic`), GNU Make, and Python 3 to run
the test suites. No external dependency, package manager, or network
access is required — see `README.md` §5 and
`docs/BUILD_AND_TESTING.md` §1 for the full environment detail.

```bash
$ make              # builds ./MQSim
$ make help          # lists every public build/test target
```

## Source organization

- `src/host/` — host-side I/O flow generators (synthetic, trace-based,
  ZNS, FDP, KV/MoE).
- `src/ssd/` — the device model: FTL (address mapping, GC/WL, flash
  block management, transaction scheduling), data cache, NAND backend
  timing (ONFI Conventional/SCA).
- `src/storage_subsystem/` — topology builders (SingleSSD,
  SplitFTLSimple, JBOF) and the DPU compute-contention model.
- `src/kvgen/` — the experimental KV/MoE workload-generation backend.
- `src/utils/` — shared utilities, including the vendored `rapidxml`
  parser and the physical-configuration digest/provenance mechanism.

See `docs/ARCHITECTURE.md` for the full, source-checked component
breakdown and extension points before adding a new subsystem or
topology.

## Code style and conventions

Legacy code migrates toward this convention gradually. Apply it to all
new and refactored code; never rename an existing public interface
solely for style, since that breaks source and binary compatibility for
no behavioral gain.

| Element | Convention | Example |
|---|---|---|
| Directories | `lower_snake_case` | `address_mapping/` |
| Files | PascalCase matching the main type | `TransactionScheduler.cpp` |
| Classes/structs | PascalCase nouns | `TransactionScheduler` |
| Methods/free functions | PascalCase, verb-first | `SubmitTransaction`, `ParseConfiguration` |
| Namespaces | lowercase, short | `mqsim::address_mapping` |
| Private/protected members | `camelCase_` (trailing underscore) | `queueDepth_` |
| Public member variables | camelCase (avoid when possible) | `channelId` |
| Local variables / parameters | camelCase | `arrivalTime` |
| Booleans | `is`/`has`/`can`/`should` prefix | `isIdle`, `hasPendingRequests` |
| Enum types | PascalCase | `TransactionType` |
| Enum values | PascalCase, `enum class` only | `TransactionType::Read` |
| Constants | `kPascalCase` (`constexpr`/`static constexpr`/`inline constexpr`, never `#define`) | `kDefaultQueueDepth` |
| Macros | `SCREAMING_SNAKE_CASE`, only when unavoidable (include guards, preprocessor conditionals) | `MQSIM_ENABLE_DEBUG_LOGS` |

**Current reality** (see `docs/ARCHITECTURE.md`): the codebase
predominantly uses `snake_case` member variables and PascalCase-ish folder
names today. This is accepted, pre-existing legacy, not a defect — do not
perform a wholesale rename. Apply the table above only to new files and to
members actually being added or substantially rewritten in a file already
under active change.

**Ownership and lifetime management**:

- `std::unique_ptr` for owned components; references/raw pointers only
  for non-owning links with an externally-guaranteed lifetime.
- `std::shared_ptr` is not a default ownership choice — only when shared
  lifetime is genuinely required and cannot be expressed as
  `std::unique_ptr` plus non-owning references.
- Before classifying any member as a leaf-ownership conversion
  candidate, check `tests/unit/*.cpp` for a direct assignment to it, not
  only `src/` — a production-only search misses test rigs that borrow a
  member's address without intending to own it (see
  `docs/ARCHITECTURE.md`'s own worked example, `FTL`'s four core
  components).
- Typed handler interfaces or `std::function` for cross-component
  notification instead of raw function pointers, except on a
  performance-sensitive hot path, where a direct call or template
  callback is preferred over `std::function`'s indirection — measure
  before converting an existing raw-function-pointer callback; style
  alone is not sufficient justification.

**Compatibility**:

- A wholesale mechanical rename or refactor bundled into an unrelated
  change is not acceptable. Modernization is applied incrementally, on
  files already being substantially touched, starting from the leaves
  of the ownership graph (objects nothing else borrows a raw pointer to)
  and working inward toward more deeply shared components.
- Never rename or remove a public interface, XML element, or output
  field solely for consistency; a compatibility-relevant change is a
  deliberate decision (see "Adding or modifying a feature" below), not
  a side effect of a style pass.

**Other patterns**:

- Component-based design with narrow public APIs and explicit ownership.
- `enum class` for every finite-value type; no unscoped `enum` (names
  leak into the enclosing scope).
- Simulation events only for genuinely time-dependent behavior,
  registered by the object that owns and handles them — never as a
  general message bus between components.
- Parse configuration into typed parameter-set objects before
  constructing components; low-level components never read
  global/static configuration state directly.

## Adding or modifying a feature

- Read `docs/FEATURES.md`'s entry for the nearest existing feature
  before adding a new one, to match this project's conventions for
  what "Implemented," "Qualified," and a stated limitation mean here.
- Keep execution deterministic: a given configuration plus a given
  seed must always produce the same output. Do not introduce
  wall-clock-, thread-order-, or hash-iteration-order-dependent
  behavior into any code path a test or example depends on.
- If a change affects the resolved physical configuration or output
  schema, read `docs/OUTPUT_REFERENCE.md`'s note on
  `Physical_Configuration_Provenance` digest semantics first — a
  schema or digest-input change is a compatibility-relevant decision,
  not a routine one.
- New experimental (not yet qualified) functionality should be
  disclosed as such wherever it is documented, using this project's
  standard notice:

  > **Experimental** — This capability is part of ongoing \[...]
  > research and remains under active development. Its validation is
  > incomplete, and its modeling assumptions and interfaces may
  > evolve. It is not part of the formally qualified core feature set
  > of MQSim 2.0.

## Core vs. experimental test classification

`tests/build/test_inventory.json` is the authoritative, machine-readable
mapping from public `make test*` targets to the test suites and
example directories each one runs. Classify a new test by what it
actually depends on, not by which directory it happens to sit in:

- **`core`**: depends only on stable, qualified mechanisms (storage
  subsystem, NVMe/ZNS/FDP, ONFI, pSLC, Split-FTL/JBOF/DPU). Runs under
  `make test`/`make test-all` and is expected to pass; a core failure
  blocks the release.
- **`experimental`**: depends on the KV/MoE AI-workload framework.
  Runs separately under `make test-experimental`, and a known,
  disclosed experimental failure does not block `make test`.

Add a new core-storage script to the `storage_core.scripts` list (or
the corresponding list for `examples_core`/`examples_experimental`);
do not hand-wire a new suite into `run_tests.py` outside the
inventory. If a new test is expected to fail for a known, root-caused
reason, record it under that suite's own `known_red` (or
`resolved_findings`, once fixed) block rather than silently excluding
it or marking it experimental to avoid showing a failure.

## Running regression tests

```bash
$ make test                # mandatory core regression (unit+NVMe+ZNS+storage)
$ make test-examples        # the 12 qualified core research examples
$ make test-experimental     # KV + MoE qualification (known outstanding failures)
$ make test-all               # everything
```

See `docs/BUILD_AND_TESTING.md` for every individual target, switch,
and the exact meaning of a PASS/FAIL/SKIP/BLOCKED result. Known,
already-disclosed outstanding issues are listed in
`docs/SUPPORT_AND_LIMITATIONS.md` — check there before treating a result
as a new regression.

## Submitting a bug report

A reproducible report needs: the exact command (binary, `-i`/`-w`
arguments, any environment variable), the full configuration/workload
XML (or a minimal one that still reproduces it), the exact observed
output (stdout/stderr, or the relevant result-document fields), and
what you expected instead. Check `docs/SUPPORT_AND_LIMITATIONS.md` first
— if your report matches a listed item, it is already tracked.

## Documentation quality standards

Documentation in `docs/`, `examples/`, and `README.md` is read by
researchers unfamiliar with MQSim's internals. Apply these standards
when writing or revising it:

- Prioritize clarity over brevity; do not compress a passage to the
  point of ambiguity or omission for the sake of shortness.
- Write in complete sentences with explicit subjects, not clipped
  fragments or bullet-only shorthand that assumes context the reader
  does not yet have.
- State mechanisms, assumptions, causes, and consequences explicitly
  rather than only naming a result — explain *why* a behavior occurs
  and what it implies, not just *that* it occurs.
- Define project-specific terminology at its first use in a document,
  rather than assuming a reader already knows this project's vocabulary.
- Preserve equations, numerical values, units, and stated limitations
  exactly as derived; do not drop precision or caveats to make a
  passage read more simply.
- Verify every technical claim against the current implementation or
  measured evidence before writing it down; do not restate an earlier
  description that may no longer match the code.
- Write from the perspective of an external researcher encountering
  MQSim for the first time, not from the perspective of someone already
  familiar with its internals.
- When revising existing documentation, change only passages that are
  genuinely unclear, inaccurate, or incomplete; do not rewrite material
  that already meets these standards merely to demonstrate activity.

## Licensing and attribution questions

This project is MIT-licensed (`LICENSE`); the vendored `rapidxml`
library has its own notice in `src/utils/rapidxml/license.txt`.
Licensing or attribution questions beyond what those files already state
(for example, about a specific contribution's provenance) should be
raised with the maintainer rather than resolved unilaterally in a
pull request.
