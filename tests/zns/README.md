# ZNS Test Suite

Tests are written **before** the ZNS implementation lands. Initially **every test in this directory will FAIL** because the simulator doesn't yet understand `<BlockManagementMode>ZNS</BlockManagementMode>`. As each implementation phase completes, the corresponding tests should turn green.

See `TESTING_PLAN.md` for the full catalog and phase-to-test mapping.

## Layout

```
tests/zns/
├── README.md                       # this file
├── TESTING_PLAN.md                 # full catalog and acceptance criteria per phase
├── run_tests.py                    # harness
├── common/
│   └── base_ssdconfig.xml          # canonical base config (documentation only)
└── <CategoryID>_<short_name>/
    ├── ssdconfig.xml               # SSD configuration for this test
    ├── workload.xml                # workload definition for this test
    ├── expected.json               # assertions for this test
    └── description.md              # 1-2 paragraph human summary
```

## Running the suite

From the repository root:

```bash
# Run every test
python tests/zns/run_tests.py

# Only run tests for phases <= 4 (useful during incremental implementation)
python tests/zns/run_tests.py --max-phase 4

# Run a single test
python tests/zns/run_tests.py --test A01_boot_minimal_zns

# Verbose: stream MQSim's stdout/stderr
python tests/zns/run_tests.py --verbose
```

The harness:

1. For each test folder, copies `ssdconfig.xml` and `workload.xml` into a per-test scratch directory under `tests/zns/_runs/<test_id>/`.
2. Invokes the MQSim binary with `-i scratch/ssdconfig.xml -w scratch/workload.xml`, piping an empty stdin so `cin.get()` in `main.cpp` returns immediately.
3. Parses the output `workload_scenario_1.xml` if it exists.
4. Evaluates each assertion in `expected.json` (see schema below) and prints `PASS` / `FAIL` / `ERROR`.
5. At the end, prints a summary table.

Exit code is 0 only if every test passes (or is intentionally skipped).

### MQSim binary discovery

The harness looks, in order:

1. `MQSIM_BIN` environment variable
2. `./MQSim.exe` (Windows build artifact at repo root)
3. `./MQSim` (Linux build artifact at repo root)

## Assertion schema (`expected.json`)

Each test's `expected.json` is a JSON object with one optional top-level key per assertion category:

```jsonc
{
  "phase": 1,                                  // implementation phase this test targets (P1..P11)
  "should_simulator_succeed": true,            // does MQSim exit 0?
  "exit_code": 0,                              // (optional) exact required exit code

  "stdout_contains": ["ZNS block manager is enabled"],
  "stdout_does_not_contain": ["GC executed"],
  "stderr_contains": [],
  "stderr_does_not_contain": ["mutually exclusive"],

  "output_xml_path_exists": [                  // XPath-ish paths that must exist
    "MQSim_Results/SSDDevice/SSDDevice.ZNS"
  ],

  "output_xml_attr_equals": [                  // [path, attribute_name, expected_value]
    ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Total_Zones", "16"],
    ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Zone_Capacity_Sectors", "2048"]
  ],

  "output_xml_attr_at_least": [                // [path, attribute_name, lower_bound_inclusive]
    ["MQSim_Results/SSDDevice/SSDDevice.ZNS", "Max_Concurrent_Open_Zones_Observed", 1]
  ],

  "output_xml_attr_at_most": [                 // [path, attribute_name, upper_bound_inclusive]
    ["MQSim_Results/SSDDevice/SSDDevice.FTL", "Total_GC_Executions", 0]
  ],

  "output_xml_text_equals": [                  // [path, expected_inner_text]  (for <Tag>VALUE</Tag>)
    ["MQSim_Results/SSDDevice/SSDDevice.ZNS/Zone_State_Histogram/FULL", "1"]
  ]
}
```

### Path syntax

Paths are slash-separated tag names matching the MQSim output XML tree, starting at the root. The harness walks the tree top-down using the **first** matching child at each step. Attributes are matched on whichever element the path resolves to.

When the same tag name appears multiple times at the same level (e.g., multiple `<Host.IO_Flow>` children), use 1-based index suffix: `Host/Host.IO_Flow[2]/Name`.

### Assertion outcomes

- `PASS` — all assertions hold.
- `FAIL` — one or more assertions failed; details printed.
- `ERROR` — simulator crashed, timed out, or produced no output XML.
- `SKIP` — test marked unrunnable on current platform or below current phase.

## Authoring new tests

1. Create `tests/zns/<CategoryID>_<short_name>/`.
2. Drop in `ssdconfig.xml`, `workload.xml`, `expected.json`, `description.md`.
3. Append the test to `TESTING_PLAN.md` under the appropriate category.
4. Re-run the harness.

## Reproducibility

- The SSD seed (`<Seed>1</Seed>`) and all IO-flow seeds are pinned to `1`. Re-runs of the same test must yield byte-identical output XML where the values being asserted are concerned.
- The harness sets the random seed used by Python's `random` module if any test ever needs in-harness randomness (none do today).

## Known platform quirks

- **Windows**: `main.cpp` ends with a blocking `cin.get()`. The harness pipes an empty stdin, which on Windows requires `subprocess` with `stdin=subprocess.DEVNULL`. The harness handles this transparently.
- **Linux**: the binary is named `MQSim`, not `MQSim.exe`. Use `make` (from the README) to build.

