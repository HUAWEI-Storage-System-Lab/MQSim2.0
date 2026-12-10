# Cross-platform execution-order diagnostic

`execution_order_diagnostic.cpp` is the companion to
`random_portability_diagnostic.cpp` (see this directory's own `README.md`
for that one). The random-number-conversion hypothesis was investigated
first and substantially weakened by an actual paired macOS/Linux run (see
`docs/CROSS_PLATFORM_RNG_INVESTIGATION.md`). This tool investigates the
revised hypothesis: **implementation-dependent `unordered_map`/
`unordered_set` iteration order**, at the two specific sites this
investigation identified as plausible or confirmed:

- **Section A**: `MQSimEngine::Engine`'s own `_ObjectList`
  (`std::unordered_map<std::string, SimObject*>`), exercised through the
  REAL, unmodified `Engine::StartSimulation()` (not a reimplementation) --
  this three-pass loop (`SetupTriggers`, then `ValidateSimulationConfig`,
  then `StartSimulation`) visits every registered simulation object in
  `_ObjectList`'s own native iteration order, which depends on
  `std::hash<std::string>` -- an algorithm the C++ standard explicitly
  does NOT require to agree between library implementations. Confirmed
  relevant (not merely suspected): `IOFlowSynthetic`'s own `QUEUE_DEPTH`
  generator path registers its first request-generation event at a
  fixed, shared timestamp (`(sim_time_type)1`) during this exact pass --
  for any configuration with more than one such flow, their relative
  initial-event order depends on this iteration order.
- **Section B**: the exact key type and container shape
  `TSUBase::issueCommandToChip`'s "baseline multiplane dispatch" path uses
  (`std::unordered_map<flash_page_ID_type, ...>`, i.e. `uint32_t` keys) --
  **confirmed causal** in this investigation via a controlled, isolated,
  reverted source-level experiment: forcing a sorted (platform-
  independent) visitation order over this exact container changed
  Example 06's conventional-FDP arm's `total_gc_executions`/
  `total_gc_page_movement`/`device_response_time_write_us` substantially
  and reproducibly on this one macOS build alone (94 vs. 107 GC
  executions; 30,902.7 vs. 15,378.1 us write response time), while
  leaving the ZNS arm (no GC pressure) completely unaffected. This
  section does not re-run the simulator -- it populates the identical key
  type/shape directly (16 representative `uint32_t` keys) and prints the
  resulting native iteration order, which is enough to compare across
  platforms directly.

## Running it

```
g++ -std=c++17 -I ../../../src -I ../../../src/sim -I ../../../src/utils \
  execution_order_diagnostic.cpp \
  ../../../src/sim/Engine.cpp ../../../src/sim/EventTree.cpp \
  ../../../src/utils/LogicalAddressPartitioningUnit.cpp \
  -o /tmp/exec_order_diag
/tmp/exec_order_diag > my_output.txt
diff my_output.txt execution_order_diagnostic.macos_baseline.txt
```

No full MQSim build is required -- only the three listed translation
units (the real, unmodified `Engine`/`EventTree`/
`LogicalAddressPartitioningUnit`), plus this diagnostic's own small
driver.

## Interpreting the result

- **Section A's object visitation order differs** between platforms:
  direct confirmation that `_ObjectList`'s `std::hash<std::string>`-
  dependent iteration order is platform-sensitive, as expected. This
  alone does not prove it changes simulation OUTPUT (that depends on
  whether a given configuration has multiple objects registering
  same-timestamp events during this pass, as `IOFlowSynthetic`'s
  `QUEUE_DEPTH` path does) -- but it is the necessary precondition for
  that mechanism to matter at all, and is cheap to check first.
- **Section B's native iteration order differs** between platforms (it
  reads `15 14 13 ... 0` on this macOS/libc++ build -- reverse insertion
  order): this is the SAME key type and shape as the already-confirmed-
  causal `TSUBase` dispatch site. A difference here is strong, direct
  evidence that the reviewer's own Linux/libstdc++ build visits this
  exact container differently than this macOS/libc++ build does, which
  -- combined with the controlled experiment already run on macOS proving
  this traversal order changes simulation output -- would make this the
  leading, well-evidenced explanation for the reported divergence.
- **Both sections agree** between platforms: this specific mechanism is
  not the explanation after all (on these two particular platforms/
  library versions), and the search should move to the next item on the
  investigation's own list (simultaneous-event ordering through some
  other path, or a floating-point computation elsewhere).
