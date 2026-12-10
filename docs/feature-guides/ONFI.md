# ONFI Feature Guide

MQSim 2.0's ONFI 5.0/6.0 NV-LPDDR4 timing support: Conventional and Smart
Command Addressing (SCA) protocols, alongside the legacy NVDDR2 timing
path (unchanged, and still the default). Written for someone configuring
and running MQSim, not for someone modifying its source. For the detailed
timing equations, constants, and specification-to-code correspondence,
see [`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md).

## What this is

A **timing model** for an event-driven simulator: it decides, in simulated
nanoseconds, when a command/address phase, a data burst, and array
execution each begin and end, for Conventional and SCA, at any ONFI
5.0/6.0 NV-LPDDR4 speed bin, with a device-configurable (or
reference-default) address-cycle geometry. Every constant is cited to an
ONFI 6.0 table, derived from one, or explicitly marked
`VENDOR_DEFINED`/`NOT_ONFI_SPECIFIED` — nothing is silently invented. It
is not an electrical-level model, not a protocol-exchange emulator, and
not validated against real NAND silicon — see "Known limitations" below.

## Supported interface technologies

| Technology | `Flash_Comm_Protocol` | Notes |
|---|---|---|
| Legacy NVDDR2 | `NVDDR2` (default) | MQSim's own pre-existing constants, not ONFI-table-derived. Unaffected by anything below — a configuration that never mentions an ONFI element behaves exactly as it always has. |
| ONFI 5.0/6.0 Conventional | `NVLPDDR4`, `ONFI_Protocol_Mode=CONVENTIONAL` (default once NVLPDDR4 is selected) | Standard command/address/data sequencing. |
| ONFI 6.0 Smart Command Addressing (SCA) | `NVLPDDR4`, `ONFI_Protocol_Mode=SCA` | Lets multiple LUNs on the same channel share the DQ bus at **command granularity** (not true mid-burst preemption — see "Known limitations"). ONFI 6.0 only; rejected under `ONFI_Revision=ONFI_5_0`. |

## Enabling ONFI timing

```xml
<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>
<ONFI_Revision>ONFI_6_0</ONFI_Revision>          <!-- or ONFI_5_0 -->
<ONFI_Protocol_Mode>SCA</ONFI_Protocol_Mode>     <!-- or CONVENTIONAL (default) -->
<ONFI_Timing_Mode>21</ONFI_Timing_Mode>
```

`ONFI_Revision` and `ONFI_Timing_Mode` are **required** once
`Flash_Comm_Protocol=NVLPDDR4` — neither has a default, so a revision or
mode is never chosen silently. `ONFI_Protocol_Mode=SCA` requires
`ONFI_Revision=ONFI_6_0` (SCA does not exist in the ONFI 5.0 Gold spec).

## Supported timing modes and transfer rates

27 modes (0–26), double-data-rate, with two revision ceilings:
**ONFI 5.0** supports modes 0–19 (ceiling 2400 MT/s); **ONFI 6.0**
continues the identical table through mode 26 (ceiling 4800 MT/s). Rate
resolution is **exact**, never rounded to a neighboring bin. See
[`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) §1 for the full per-mode
cycle-time table.

## Address-cycle configuration

```xml
<ONFI_Column_Address_Cycles>2</ONFI_Column_Address_Cycles>  <!-- optional, default 2 -->
<ONFI_Row_Address_Cycles>3</ONFI_Row_Address_Cycles>        <!-- optional, default 3 -->
```

Valid range **1–15** (the representable range of the 4-bit Parameter Page
fields, ONFI 6.0 Sec 6.7.1.19). The 2/3 default is the specification's own
illustrative convention, not a universal hardware constant — both fields
are additionally validated against the configured device geometry
(column cycles must address the configured page capacity; row cycles must
address every page/block/plane/LUN combination). See
[`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) §2 for the exact formulas
and worked packet-count examples.

## Conventional timing overrides

Fifteen `ONFI_Override_t_XXX` elements (one per Conventional
interface-timing constant: `t_RC`, `t_DSC`, `t_DBSY`, `t_CS`, `t_RR`,
`t_WB`, `t_WC`, `t_ADL`, `t_CALS`, `t_DQSRE`, `t_RPRE`, `t_RHW`, `t_CCS`,
`t_WPST`, `t_WPSTH`), each a non-negative double that replaces the
specification-derived value; unstated parameters keep their spec value.
**Conventional-only** — SCA has no override parameters of its own (Table
5-9's constants have no one-for-one correspondence to the Conventional
symbols), and stating any `ONFI_Override_*` under
`ONFI_Protocol_Mode=SCA` is refused explicitly.

`Channel_Transfer_Rate`, if explicitly stated under NVLPDDR4, must exactly
equal the resolved timing mode's nominal rate (`ONFI_Timing_Mode` is
authoritative) or the run is refused — it is never silently ignored or
silently allowed to win.

## Valid and invalid combinations

Every rule below is a real, explicit rejection in `ValidateAndAbortOnError`
(`src/ssd/DeviceParameterSet.cpp`), driven end-to-end by
`tests/storage/test_onfi_public_config.py` (case E, 14 rejection scenarios,
all passing):

| Condition | Refused because |
|---|---|
| `Flash_Comm_Protocol=NVDDR2` with `ONFI_Revision` ≠ `LEGACY` stated | "contradictory with ONFI_Revision=..." |
| `Flash_Comm_Protocol=NVDDR2` with `ONFI_Protocol_Mode`/`ONFI_Timing_Mode`/any `ONFI_Override_*`/either address-cycle field stated | each is "only meaningful once Flash_Comm_Protocol=NVLPDDR4" |
| `Flash_Comm_Protocol=NVLPDDR4` with `ONFI_Revision=LEGACY` or unstated | "requires ONFI_Revision to be ONFI_5_0 or ONFI_6_0" |
| `ONFI_Protocol_Mode=SCA` with `ONFI_Revision=ONFI_5_0` | "SCA requires ONFI_Revision=ONFI_6_0" |
| `ONFI_Timing_Mode` unstated under NVLPDDR4 | "requires ONFI_Timing_Mode to be specified explicitly" |
| `ONFI_Timing_Mode` outside the revision's legal range | names the valid `0..N` range for that revision |
| `Channel_Transfer_Rate` stated and ≠ the resolved mode's rate | "ONFI_Timing_Mode is authoritative...omit...or set it to exactly N" |
| Any `ONFI_Override_*` under `ONFI_Protocol_Mode=SCA` | "no SCA-specific override parameters are implemented" |
| An override value < 0 | "timing parameters must be non-negative" |
| `ONFI_Column_Address_Cycles`/`ONFI_Row_Address_Cycles` outside 1–15 | "is not representable": ONFI 6.0 Parameter Page Byte 101 packs each into 4 bits |
| Column cycles cannot address the configured page capacity | "cannot reach every byte of the configured N-byte page" |
| Row cycles cannot address the configured die/plane/block/page combination | "cannot reach every one of the configured N...combinations" |

**Intentionally not configurable**: SCA-specific timing overrides;
PI-LTT as electrically distinct from LTT (every profile built is the LTT
variant); multiple independent CA_CE# domains per channel (one shared CA
bus + one shared DQ bus per MQSim channel).

## Configuration examples

Three minimal `Device_Parameter_Set` fragments —
[`../../examples/07-onfi/onfi5_conventional.xml`](../../examples/07-onfi/onfi5_conventional.xml),
[`onfi6_conventional.xml`](../../examples/07-onfi/onfi6_conventional.xml),
[`onfi6_sca.xml`](../../examples/07-onfi/onfi6_sca.xml) — each the exact
`<Flash_Comm_Protocol>`-through-timing block verified against the real
binary (`test_onfi_public_config.py` case C2 for SCA; `test_sca_dispatch.py`
end-to-end). These are **fragments**, not standalone configs: each
replaces that same block in a complete `ssdconfig.xml` (such as
`tests/nvme/common/base_ssdconfig.xml`); running one directly as a full
`-i` file fails validation, since it carries no geometry/host parameters
at all.

To build a runnable config from a fragment:

```python
import re
base = open("tests/nvme/common/base_ssdconfig.xml").read()
frag = open("examples/07-onfi/onfi6_sca.xml").read()
base = re.sub(r"<Flash_Comm_Protocol>.*?</Flash_Comm_Protocol>", frag.strip(), base, count=1)
# base_ssdconfig.xml's default Channel_Transfer_Rate (1600, for NVDDR2)
# conflicts with ONFI_Timing_Mode 21's NV-LPDDR4 rate; ONFI_Timing_Mode is
# authoritative, so state the NV-LPDDR4 rate explicitly instead of omitting it.
base = re.sub(r"<Channel_Transfer_Rate>.*?</Channel_Transfer_Rate>",
              "<Channel_Transfer_Rate>3200</Channel_Transfer_Rate>", base, count=1)
open("/tmp/mqsim-onfi-example/ssdconfig.xml", "w").write(base)
```

`tests/storage/test_onfi_public_config.py`'s own `with_protocol`/
`base_configs` helpers automate exactly this substitution.

## Running a representative simulation

```sh
$ mkdir -p /tmp/mqsim-onfi-example
$ cp tests/nvme/common/base_workload.xml /tmp/mqsim-onfi-example/workload.xml
# ...build ssdconfig.xml via the substitution above...
$ (cd /tmp/mqsim-onfi-example && /path/to/MQSim -i ssdconfig.xml -w workload.xml)
```

For a complete, reproducible SCA-vs-Conventional comparison with analysis,
see the canonical example: [`examples/07-onfi/`](../../examples/07-onfi/).

## Output statistics

Every run with `Flash_Comm_Protocol=NVLPDDR4` appends six attributes to
the result document's `Physical_Configuration_Provenance` element:
`ONFI_Revision`, `ONFI_Interface_Family`, `ONFI_Protocol_Mode`,
`ONFI_Timing_Mode`, `ONFI_Resolved_Rate_MTps`, `ONFI_Address_Cycles_Source`,
`ONFI_Effective_Timing_Parameters`, and `ONFI_Parameter_Sourcing` — the
exact resolved constants used and whether each came from a cited spec
table, a vendor-level assumption, or an explicit override. A legacy NVDDR2
run appends none of these. See
[`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) §8 for the full attribute
reference and digest interaction.

## Supported mechanisms and known limitations

**Qualified**: ONFI 5.0 Conventional (modes 0–19), ONFI 6.0 Conventional
(modes 0–26), ONFI 6.0 SCA (modes 0–26, CA/DQ resource arbitration,
multiplane, one-shot, suspend/resume, cross-LUN contention), address-cycle
geometry validation, CA selection-window timing, and legacy NVDDR2
(unmodified) — each backed by dedicated, passing test suites
(`test_onfi_timing_profiles`, `test_sca_channel_arbiter`,
`test_sca_dispatch.py`, `test_onfi_public_config.py`; see
[`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) §10 for exact commands and
counts).

**Explicitly not qualified**: SCA-specific timing overrides (not
implemented); PI-LTT as electrically distinct from LTT; multiple
independent CA_CE# domains per channel; mid-burst DQ preemption (the
SCP/SCE pause state machine exists and is unit-tested in isolation, but no
dispatch path ever invokes it — SCA's modeled benefit is
command-granularity sharing only); GC policies other than `RGA` under
ONFI SCA specifically (a pre-existing, ONFI-orthogonal scope boundary, not
evaluated here).

**Not validated against real NAND silicon.** Every constant is derived
from the ONFI 6.0 Final specification text and figures, not measured on
silicon. Two constants the specification itself never gives a numeric
value (`t_CCS`, `t_DBSY`) are carried forward as pre-existing
vendor-level assumptions, disclosed as `VENDOR_DEFINED` in every run's
provenance. See [`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) §9 for the
full technical limitations, including the one residual CA
continuation/fresh-selection interpretation choice and the unresolved
tCCSR/tCCSW specification gap.

## See also

- [`examples/07-onfi/`](../../examples/07-onfi/) — the canonical,
  reproducible SCA-vs-Conventional comparison.
- [`ONFI_TIMING_MODEL.md`](ONFI_TIMING_MODEL.md) — equations, constants,
  specification-to-code correspondence, and verification coverage.
- [`../CONFIGURATION_REFERENCE.md`](../CONFIGURATION_REFERENCE.md) — every
  ONFI XML element alongside every other configuration parameter.
