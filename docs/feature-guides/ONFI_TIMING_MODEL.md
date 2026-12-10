# ONFI Timing Model — Technical Reference

Detailed reference for understanding, evaluating, or extending MQSim's
ONFI 5.0/6.0 NV-LPDDR4 timing model (`src/ssd/ONFITimingProfiles.cpp`,
`ONFIConventionalTimingProfile.cpp`, `SCATimingProfile.cpp`,
`SCAChannelArbiter.*`, `NVMPHYONFINVDDR2.cpp`). For configuring and running
ONFI simulations, see [`ONFI.md`](ONFI.md) instead — this document assumes
that guide's terminology and does not repeat it.

## 1. Timing-mode (speed-bin) table

`ONFITimingProfiles.cpp`'s `kModeTable` (27 rows, modes 0–26) follows
ONFI 6.0 Sec 4.15's own tables — the cycle time is `tRC(avg)`/`tDSC(avg)`
(Tables 4-36/4-38), identical for both read and write, and identical for
Conventional and SCA (the tables are headed as applying to both protocols,
checked independently in `test_onfi_timing_profiles.cpp`'s
`caseSCADurations`). The transfer rate is double the table's own clock
frequency (double-data-rate).

| Mode | Cycle time (ns) | Rate (MT/s) | | Mode | Cycle time (ns) | Rate (MT/s) |
|---|---|---|---|---|---|---|
| 0 | 30.000 | 66 | | 14 | 1.364 | 1466 |
| 1 | 25.000 | 80 | | 15 | 1.250 | 1600 |
| 2 | 15.000 | 133 | | 16 | 1.111 | 1800 |
| 3 | 12.000 | 166 | | 17 | 1.000 | 2000 |
| 4 | 10.000 | 200 | | 18 | 0.909 | 2200 |
| 5 | 7.500 | 266 | | **19** | **0.833** | **2400 — ONFI 5.0 ceiling** |
| 6 | 6.000 | 333 | | 20 | 0.714 | 2800 |
| 7 | 5.000 | 400 | | 21 | 0.625 | 3200 |
| 8 | 3.750 | 533 | | 22 | 0.555 | 3600 |
| 9 | 3.000 | 667 | | 23 | 0.500 | 4000 |
| 10 | 2.500 | 800 | | 24 | 0.476 | 4200 |
| 11 | 1.875 | 1066 | | 25 | 0.455 | 4400 |
| 12 | 1.667 | 1200 | | **26** | **0.417** | **4800 — ONFI 6.0 ceiling** |
| 13 | 1.500 | 1333 | | | | |

ONFI 5.0 defines modes 0–19 for NV-LPDDR4 (Table 4-80); ONFI 6.0 continues
the identical table to mode 26. This ceiling — not the transfer rate alone
— is what `ModeIsLegalFor(revision, mode)` actually checks; "supports ONFI
6.0" does not reduce to "runs fast" (`caseRevisionCeilings`).

Rate → mode resolution (`ModeForRate`) is **exact**, never rounded to a
neighboring bin: 3000 MT/s and MQSim's own legacy default rate (300 MT/s)
are both refused as not a defined speed bin.

**The revision difference, precisely**: only two Conventional constants
differ between ONFI 5.0 and ONFI 6.0: `t_ADL` (400ns → 412ns, Table 4-77
vs Table 4-34) and `t_DQSRE`'s minimum (2ns → 1ns — this model takes the
*maximum*, 25ns both revisions, so this difference is invisible in
practice). Every other Conventional constant, and every SCA constant, is
identical across the two revisions at the same mode.

## 2. Address-cycle calculation

ONFI 6.0 Sec 6.7.1.19 (Parameter Page Byte 101, "Number of Address Cycles")
states column/row address-cycle counts are **device-dependent** — Bits 0–3
(row) and Bits 4–7 (column), both "shall be greater than zero". The section
adds its own caveat: *"Throughout this specification examples are shown with
2-byte column addresses and 3-byte row addresses. However, the host is
responsible for providing the number of column and row address cycles"* —
i.e. 2/3 is the spec's own illustrative convention, not a universal hardware
constant.

`ONFI_Column_Address_Cycles`/`ONFI_Row_Address_Cycles` (see
[`ONFI.md`](ONFI.md)) default to this reference convention (2, 3) and MAY be
set explicitly to any device-specific value in **1–15** (the representable
range the 4-bit Parameter Page fields allow), subject to two geometry checks
`ValidateAndAbortOnError` enforces:

- **Column cycles** must address the configured `Page_Capacity` in bytes
  (ONFI 6.0 Sec 4.3: "The column address identifies the byte or word within
  a page to access"): `256^column_cycles ≥ Page_Capacity`.
- **Row cycles** must address every configured page/block/plane/LUN
  combination (same section: "The row address identifies the page, block,
  and LUN to be accessed" — plane and LUN are folded into the row address
  space here, since MQSim's geometry model has no separate plane-address
  field): `256^row_cycles ≥ Die_No_Per_Chip × Plane_No_Per_Die ×
  Block_No_Per_Plane × Page_No_Per_Block`.

**Packet-count derivation** (for both Conventional and SCA — feeds the
duration formulas in §3-4 below):

| Operation | Packets | Why |
|---|---|---|
| Read / Program (and SCA's Change Read Column Enhanced) | `2 + column_cycles + row_cycles` | opcode + column + row + trailing confirm opcode — ONFI 6.0 Sec 6.21 Fig 6-28's "06h-C1-C2-R1-R2-R3-E0h" |
| Erase | `2 + row_cycles` | opcode + row-only address + trailing confirm opcode — erase has no column address at all |

Two concrete, test-verified examples (`caseAddressCycleConfigurations` in
`test_onfi_timing_profiles.cpp`):

| Column | Row | Read/Program packets | Erase packets | SCA Change-Read-Column-Enhanced |
|---|---|---|---|---|
| 2 | 2 | 6 | 4 | 92ns (mode 21) |
| 2 | 3 (reference default) | 7 | 5 | 104ns (mode 21) |

Both are correct — for their respective device geometries. Neither is a
universal constant: each is simply the packet count implied by its own
address-cycle geometry, so a config comparison across two different
geometries using a single hardcoded packet count would be a configuration
error, not a timing-model ambiguity.

**Provenance**: the resolved column/row cycle counts, whether each was a
reference default or an explicit override, and the resulting packet counts
are all recorded in the run's result document — see §8 below.

## 3. Timing equations and constants

All constants below are mode-21 (3200 MT/s) values unless stated otherwise:
`t_RC=t_DSC=0.625ns`, `t_DBSY=500` (VENDOR_DEFINED), `t_CS=20`, `t_RR=20`,
`t_WB=100`, `t_WC=25`, `t_ADL=412` (ONFI 6.0), `t_CALS=15`, `t_DQSRE=25`,
`t_RPRE=25`, `t_RHW=100`, `t_CCS=300` (VENDOR_DEFINED), `t_WPST=7` (6.5ns
rounded up), `t_WPSTH=25`. SCA adds `t_CELCLK=20`, `CAPacketTime=12`
(derived, see below), `t_CDL=400`, `t_SCR=50`, `t_RPRE2=30`, `tCLKLCE=20`,
`tCEH2=30`, `t_SCD=50`, `t_WPRE2=25`. Every constant is cited to its ONFI
6.0 table in `src/ssd/ONFITimingProfiles.cpp` and disclosed per-run in
`ONFI_Parameter_Sourcing` (§8).

### Conventional protocol (`ONFIConventionalTimingProfile.cpp`)

`N = 2 + column_cycles + row_cycles` (Read/Program), `M = 2 + row_cycles`
(Erase) — see §2. `N1 = N - 1`.

```
ReadCommandTime[k]     = t_CS + N·t_WC + (k-1)·(t_DBSY + N·t_WC) + t_WB + t_RR
ProgramCommandTime[1]  = t_CS + N·t_WC + t_ADL + t_WPST + t_WPSTH + t_WB + t_confirm
ProgramCommandTime[k]  = t_CS + (k-1)·(N1·t_WC + t_ADL + t_WPST + t_CALS + t_WB + t_DBSY)
                          + (N·t_WC + t_ADL + t_WPST + t_WPSTH + t_WB) + t_confirm
EraseCommandTime[k]    = t_CS + M·t_WC + (k-1)·(t_DBSY + M·t_WC) + t_WB
ProgramSuspendCommandTime = EraseSuspendCommandTime = t_CS + 3·t_WC
```

`t_confirm` is `t_WC` when `model_confirm_command=true` (always true for
ONFI 5/6 Conventional; always `false`, hence `t_confirm=0`, for legacy
NVDDR2's own frozen constructor call — see §9's preservation note) — the
trailing 10h confirm's own one-byte transfer time, charged once per
command, not per plane.

### SCA protocol (`SCATimingProfile.cpp`)

`CAPacketTime_ns = 3 × tCACI(4ns) = 12ns` — one 12-bit CA packet (4-bit
header + 8-bit body, Table 5-3) over a 2-bit DDR bus (4 bits/cycle) takes 3
cycles. `K = 2 + column_cycles + row_cycles` (Change Read Column Enhanced —
same shape as Read/Program, Fig 6-28).

```
ReadCANDTime[k]    = t_CELCLK + N·CAPacketTime + (k-1)·(t_DBSY + N·CAPacketTime)
ProgramCANDTime[1] = t_CELCLK + N·CAPacketTime
ProgramCANDTime[k] = t_CELCLK + (k-1)·(t_DBSY + N1·CAPacketTime) + N·CAPacketTime
EraseCANDTime[k]   = t_CELCLK + M·CAPacketTime + (k-1)·(t_DBSY + M·CAPacketTime)
ReadColumnChangeTime_ns = t_CELCLK + K·CAPacketTime   (mandatory, Sec 5.9.6)
SCETime_ns = SCTTime_ns = ProgramConfirmTime_ns = t_CELCLK + 1·CAPacketTime   (base/"fresh" cost)
ReadDataOutSetupTime = t_SCR + t_RPRE2
WriteDataInSetupTime = t_CDL
SuspendCANDTime = t_CELCLK + 3·CAPacketTime
```

These `...Time_ns` fields are the **fresh-selection** costs (a genuine new
CA_CE# assertion). Whether any given dispatch actually pays the
`t_CELCLK` component is decided at dispatch time by the CA selection-window
model below — not baked unconditionally into these constants.

## 4. The CA selection-window model

`SCAChannelArbiter` tracks, per `(chip, die)` LUN, the simulated instant it
last released the CA bus (`ca_last_release_time_`). At dispatch time
(`NVMPHYONFINVDDR2::scheduleCAPhase`):

```
is_continuation = (last_release[chip,die] == now)
if is_continuation:
    completion = now + packet_cost                                   # no fresh tCELCLK
else:
    earliest   = (last_release == never) ? 0 : last_release + tCLKLCE + tCEH2
    start      = max(now, earliest)
    completion = start + t_CELCLK + packet_cost                      # fresh selection
```

This is purely state-derived — no dispatch call site supplies a "this is a
continuation" hint, a design explicitly rejected in favor of state
derivation because a caller-supplied hint could drift out of sync with
what actually happened. The rule naturally reproduces the correct
classification for every real transition, because MQSim's own dispatch
code only ever calls the next CA phase synchronously, in the same event
handler, at the exact release instant, when the two phases genuinely share
one CA_CE# window:

| Transition | Elapsed time | Classification |
|---|---|---|
| Initial command → Change Read Column Enhanced | `tR` (array read) | **Fresh** |
| Change Read Column Enhanced / 12h → SCE | 0 (synchronous) | **Continuation** |
| SCE → SCT | the DQ data burst | **Fresh** |
| SCT → 10h program confirm | 0 (synchronous) | **Continuation** — these two phases share one CA_CE# window because MQSim dispatches them synchronously, in the same event handler, at the same instant |
| Queued/contended dispatch (any phase) | always > 0 by construction | **Fresh**, floor enforced |

`tCLKLCE` (20ns, last CA_CLK edge to CA_CE# deassert) and `tCEH2` (30ns,
minimum deselected pulse width) together form a turnaround floor on every
fresh selection's dispatch time, enforced identically whether the dispatch
is immediate or drained from a `WaitingSCESCA`/`WaitingSCTSCA`/
`WaitingProgramConfirmSCA` queue (a queued request cannot bypass this floor
merely because the CA bus becomes idle — `scheduleCAPhase` is the only
place any of these four dispatch functions compute a completion time,
queued or not).

CA_CE# is modeled as a **per-target** signal (ONFI 6.0 Sec 5.4; Table 5-2
explicitly allows multiple independent CA_CE# per channel): one LUN's
selection history never constrains a different LUN's own classification,
even at an identical simulated timestamp — confirmed in
`test_sca_channel_arbiter.cpp` cases 9–10. (MQSim itself models only one
CA_CE# per channel overall — see §9's limitations.)

## 5. The tCDL deadline-max computation

ONFI 6.0 Table 5-9's `tCDL` is measured from the 12h command's own final
CA_CLK edge (Fig 5-29's own bracket spans from there *through* the entire
SCE packet to just before the data burst — SCE's duration is already nested
inside the 400ns window, not stacked after it). `startDataInBurstSCA`
computes the data-in burst's earliest legal start as the **maximum** of two
independent absolute deadlines, never their sum:

```
tcdl_deadline = ProgramCAPhaseEndTime + t_CDL
sce_deadline  = SceCompletionTime + t_SCD + t_WPRE2
data_start    = max(tcdl_deadline, sce_deadline, now)
```

The uncontended case is governed by `tcdl_deadline` alone (SCE's own
~12–32ns contribution is far short of 400ns). The contended case — SCE
itself delayed past the nominal tCDL deadline by CA contention — is handled
by the same expression, with `sce_deadline` then dominating. `now` handles a
separate retry (DQ-bus contention via `WaitingDataInSCA`).

Read's analogous `ReadDataOutSetupTime` (`tSCR+tRPRE2`) is anchored
directly at SCE's own completion in the spec's own diagrams, not at an
earlier event — it was already additive-correct and needed no equivalent
fix.

## 6. Concrete numeric example

Single-plane SIMPLE program, mode 21, reference-default 2-col/3-row
geometry. A naive model that charges every phase its own unconditional
`t_CELCLK`, stacks tCDL after SCE unconditionally, and enforces no
turnaround floor, overcounts:

```
SCE(32) + [tCDL(400)] + D + SCT(32) + confirm(32) = 496 + D
```

The model this codebase implements — continuation phases skip the fresh
`t_CELCLK` charge, and the tCDL/SCE deadlines are a maximum rather than a
sum — gives:

```
SCE(12, continuation) + [max(tCDL(400), SCE-end+75)=400] + D + SCT(32, fresh) + confirm(12, continuation) = 444 + D
```

**52ns saved**, uncontended, per command, relative to the naive model —
independently re-derived (not copied from the implementation) in
`test_onfi_timing_profiles.cpp`'s `caseProgramDataLoadingDeadline` and
`test_sca_channel_arbiter.cpp`'s cases 8–10.

## 7. Specification-to-code correspondence

Classification: **V** = Implemented and verified · **A** = Implemented with
documented abstraction · **N** = Implemented but not fully verified ·
**U** = Unsupported · **X** = Incorrect or incomplete (none found).

| Feature | Spec reference | Code location | Test evidence | Result |
|---|---|---|---|---|
| NV-LPDDR4 timing-mode table (modes 0–26) | ONFI 6.0 Sec 4.15, Tables 4-36/4-38 | `ONFITimingProfiles.cpp::kModeTable` | `caseModeTable`, `caseRevisionCeilings`, `caseRateResolution` | **V** |
| Conventional Read/Program/Erase command timing | ONFI 5.0 Table 4-77/79/80, ONFI 6.0 Table 4-34/36/38 | `ONFIConventionalTimingProfile.cpp` | `caseONFI6Durations`, `caseONFI5Durations` | **V** |
| Conventional program-confirm (10h) timing | ONFI 6.0 Table 5-1 Conv. column | `model_confirm_command`/`t_confirm` | `caseONFI6Durations` (739/1898/3057/4216ns pins) | **V** |
| `ONFI_Override_*` (15 Conventional constants) | n/a (host override mechanism) | `ONFITimingOverrides` | `caseOverrides` | **V** |
| Address-cycle configuration | ONFI 6.0 Sec 6.7.1.19, Parameter Page Byte 101 | `DeviceParameterSet.cpp` | `test_onfi_public_config.py` case E (14 scenarios) | **V** |
| Geometry-aware packet-count derivation | ONFI 6.0 Sec 4.3, Fig 6-28 | `BuildConventionalProfile`/`BuildSCAProfile` | `caseAddressCycleConfigurations` | **V** |
| SCA CA/DQ resource model (ownership, mutual exclusion) | ONFI 6.0 Sec 5.4 | `SCAChannelArbiter` | `test_sca_channel_arbiter` cases 1–7 | **V** |
| SCA SCE/SCP/SCT state machine | ONFI 6.0 Sec 5.9.1–5.9.3 | `SCAChannelArbiter::StartOrResumeDQBurst`/`PauseDQBurst`/`TerminateDQBurst` | cases 5–7 | **V** (state machine); **A** — never invoked by dispatch, see §9 |
| SCA mid-burst preemption | Sec 5.9.2 (SCP pausing at a host-chosen boundary) | not dispatched | — | **A** — command-granularity sharing only; not claimed equivalent |
| Mandatory Change Read Column Enhanced (Sec 5.9.6) | Sec 5.9.6 | `startReadColumnChangeSCA` | `caseSCADurations` | **V** |
| Mandatory SCE/SCT/10h-confirm CA packets | Table 5-1, Table 6-2 Note 2 | `startSCESCA`/`startSCTSCA`/`startProgramConfirmSCA` | `caseSCADurations` | **V** |
| CA selection-window continuity (tCELCLK applicability) | Table 5-9 tCELCLK; Fig 5-16/5-29 | `SCAChannelArbiter::IsImmediateContinuation` | `test_sca_channel_arbiter` cases 8–10 | **V** |
| CA selection turnaround (tCLKLCE/tCEH2) | Table 5-9 | `EarliestLegalReassertionTime` | case 8 (floor computation); `scheduleCAPhase` (floor enforcement) | **V** |
| tCDL anchored at 12h, max-deadline against delayed SCE | Table 5-9 Note 1; Fig 5-29 | `startDataInBurstSCA` | `caseProgramDataLoadingDeadline` (uncontended + contended cases) | **V** |
| tCCSR/tCCSW (SCA column-change setup) | Table 4-2 | not separately modeled | — | **A** — spec itself never defines a numeric value (confirmed by exhaustive search); `ReadDataOutSetupTime`/`t_CDL` used as documented substitutes, not claimed equivalent |
| t_CCS, t_DBSY | ONFI 6.0 Table 4-28 (optional, vendor datasheet) | hardcoded, `VENDOR_DEFINED` | disclosed in `ONFI_Parameter_Sourcing` | **A** |
| SuspendCANDTime / Conventional suspend commands | Not in ONFI 6.0 at all (confirmed, full-text search for "suspend": zero matches) | `ONFIConventionalTimingProfile`/`SCATimingProfile` | disclosed as `NOT_ONFI_SPECIFIED` | **A** — MQSim's own pre-existing convention, not represented as spec-derived |
| PI-LTT (VccQL variant) | Table 4-34 note 3 | not distinguished from LTT | — | **U** |
| Multiple CA_CE# per channel | Table 5-2 | not modeled (one CA bus, one DQ bus per channel) | — | **U** |
| SCA-specific `ONFI_Override_*` | n/a | explicitly rejected | `test_onfi_public_config.py` (sca_override_rejected) | **U**, by explicit design |
| Legacy NVDDR2 | MQSim's own pre-existing constants (not ONFI-table-derived) | `ONFIChannelNVDDR2` | `test_onfi_public_config.py` case A | **V** (preservation, not spec conformance — legacy was never claimed ONFI-conformant) |

No row is classified **X** (incorrect or incomplete); every concrete
defect this area's own development ever found was corrected and
re-verified before this matrix was written — see §4-6 above for the
relevant before/after derivations.

## 8. `Physical_Configuration_Provenance` interpretation

Every run's result XML carries a `Physical_Configuration_Provenance`
element (written by `src/main.cpp`, alongside the existing
`Digest`/`Digest_Algorithm`/`Schema_Version`/`Scope` attributes every run —
including legacy NVDDR2 — has always carried). For a legacy NVDDR2 run, the
element self-closes immediately after `Scope`: **no ONFI attribute is
ever appended**, confirmed byte-for-byte by
`test_onfi_public_config.py` case A. For `Flash_Comm_Protocol=NVLPDDR4`, six
additional attributes are appended, in this order:

```xml
<Physical_Configuration_Provenance
    Digest="..." Digest_Algorithm="..." Schema_Version="..." Scope="..."
    ONFI_Revision="ONFI_6_0"
    ONFI_Interface_Family="NV_LPDDR4"
    ONFI_Protocol_Mode="CONVENTIONAL"
    ONFI_Timing_Mode="21"
    ONFI_Resolved_Rate_MTps="3200"
    ONFI_Address_Cycles_Source="column=REFERENCE_DEFAULT,row=REFERENCE_DEFAULT"
    ONFI_Effective_Timing_Parameters="t_RC=0.625,t_DSC=0.625,...,ReadProgramPacketCount=7,EraseResolvedPacketCount=5"
    ONFI_Parameter_Sourcing="t_RC=ONFI6.0:4.15-mode-table,...,ONFI_Column_Address_Cycles=ONFI6.0:Sec6.7.1.19-reference-default(2),..." />
```

| Attribute | Meaning |
|---|---|
| `ONFI_Revision` | `ONFI_5_0` or `ONFI_6_0` |
| `ONFI_Interface_Family` | Always `NV_LPDDR4` under this branch (unconditional, not derived from anything mode-specific) |
| `ONFI_Protocol_Mode` | `CONVENTIONAL` or `SCA` |
| `ONFI_Timing_Mode` | The configured mode index |
| `ONFI_Resolved_Rate_MTps` | The mode's nominal transfer rate, from the table in §1 |
| `ONFI_Address_Cycles_Source` | `column=` and `row=`, each `REFERENCE_DEFAULT` or `USER_OVERRIDE`, from `DeviceParameterSet::Onfi_Column_Address_Cycles_Seen`/`Onfi_Row_Address_Cycles_Seen` |
| `ONFI_Effective_Timing_Parameters` | Every raw/derived constant the built profile actually used, as `name=value` pairs, **including** `ReadProgramPacketCount`/`EraseResolvedPacketCount`/`ColumnChangeResolvedPacketCount` (SCA only) |
| `ONFI_Parameter_Sourcing` | The same names, each tagged with where its value came from: a cited spec table, `VENDOR_DEFINED` (the spec documents the constant as optional/vendor-specific with no numeric value — `t_CCS`, `t_DBSY`), `DERIVED(...)` (mechanically computed from other cited constants), `USER_OVERRIDE`, or `NOT_ONFI_SPECIFIED` (a value this codebase needed but the 309-page ONFI 6.0 Final text never defines at all — `SuspendCANDTime`, confirmed by full-text search) |

**Why this exists**: a result is only as trustworthy as the ability to
trace it back to the numbers that produced it. Before this attribute set
existed, an ONFI run's effective timing constants were invisible in its
own output — the digest changed when they did, but *which* constant
changed, and whether it came from the specification or was silently
assumed, was not recoverable from the result document itself.

**Digest interaction**: `Physical_Configuration_Provenance`'s `Digest` is
computed over the FULL canonical `Device_Parameter_Set` serialization
(`Utils::CanonicalPhysicalConfig`, `src/utils/PhysicalConfigDigest.cpp`),
which already includes `ONFI_Column_Address_Cycles`/`ONFI_Row_Address_Cycles`
(written by `DeviceParameterSet::SerializeToXml`, gated to
`Flash_Comm_Protocol=NVLPDDR4` exactly like every other ONFI field — a
legacy run's serialized text, and therefore its digest, is unaffected). No
separate digest mechanism was needed for the address-cycle fields; they
ride the existing one. Confirmed by `test_onfi_public_config.py` case G
(the digest differs between ONFI_5_0 and ONFI_6_0, and between legacy
NVDDR2 and NVLPDDR4) and `test_t3_physical_config_digest.py` (30/30,
unrelated digest-contract cases unaffected).

## 9. Technical assumptions and limitations

- **Not an electrical-level or signal-level model.** CA_CLK edges,
  CA[1:0]/DQ pin states, ODT, DBI, and strobe timing are never simulated as
  waveforms — only the aggregate durations the real protocol sequences
  imply. "tCELCLK is charged" means "N nanoseconds of simulated time
  elapse," not "a CA_CLK rising edge is scheduled."
- **Not a protocol-exchange emulator.** No actual command/address bytes are
  constructed, transmitted, or decoded; FlashChip's own internal command
  dispatch stands in for the array side.
- **Not validated against a real NAND device.** Every number here is
  derived from the ONFI 6.0 Final specification text and figures (verified
  directly against the specification PDF, not from memory or prior
  citations — see §10), not measured on silicon. Two constants ONFI itself
  never gives a numeric value (`t_CCS`, `t_DBSY`) are carried forward as
  MQSim's own pre-existing vendor-level assumptions, disclosed as
  `VENDOR_DEFINED` in every run's provenance, never represented as
  spec-derived.
- **tCELCLK accounting: resolved defects, and one residual interpretation
  choice.** Three concrete timing defects in the SCA CA selection-window
  were found and corrected (§4-6 above). The residual, not reopened: the
  classification between "continuation" and "fresh selection" is derived
  from MQSim's own dispatch call order (which phases are invoked
  synchronously, at the same simulated instant, versus separated by a real
  busy-wait or data burst) rather than from an independent electrical
  model of exactly when a real controller would choose to deassert CA_CE#.
  The spec permits (but does not mandate) either choice for most
  transitions; this implementation's choice is the one its own dispatch
  code naturally produces, documented as a judgment call, not asserted as
  the unique correct answer.
- **tCCSR/tCCSW — an unresolved specification gap, not a modeling
  choice.** ONFI 6.0 Table 4-2 states "tCCS is replaced by tCCSR and tCCSW
  in SCA protocol," but **neither symbol is given a numeric value anywhere
  in the 309-page ONFI 6.0 Final text** (confirmed by exhaustive full-text
  search of the specification PDF). The functionally analogous SCA gap
  (the delay from a column-change-type command to when data may actually
  flow) is covered by the already-tabulated `ReadDataOutSetupTime`
  (tSCR+tRPRE2) and `t_CDL`, used as-is — disclosed as the closest
  available substitute, **never claimed equivalent** to tCCSR/tCCSW's own
  (undefined) value.
- **Non-preemptive DQ sharing (by design, not a defect).**
  `SCAChannelArbiter::PauseDQBurst`/`IsDQBurstPaused`/`GetPausedRemainingTime`
  implement the SCP/SCE pause/resume *state machine* (Sec 5.9.2) and are
  unit-tested in isolation (`test_sca_channel_arbiter.cpp` cases 5–7), but
  **no dispatch code in `NVMPHYONFINVDDR2.cpp` ever calls them.** Every
  `SimEvent` in MQSim's execution core — Conventional's own combined
  command+data event included — is atomic once started; this PHY never
  interrupts an in-flight DQ burst to let a different LUN in. SCA's actual
  concurrency benefit here is **command-granularity DQ-bus sharing** (a
  different LUN's own CA/DQ phases can run while this LUN's data burst is
  in progress; once that burst completes it does not block a waiting
  LUN's own later dispatch any more than necessary) — not real mid-burst
  preemption. A blocked LUN's worst case is the full remaining duration of
  whichever burst currently holds the DQ bus. Command-granularity sharing
  and true mid-burst preemption are not interchangeable: conflating the
  two would understate a blocked LUN's worst-case latency. This remains
  unimplemented by explicit decision, not oversight.
- **PI-LTT not distinguished from LTT.** ONFI 6.0 Table 4-34's note 3
  covers both NV-LPDDR4 (LTT) and NV-LPDDR4 with VccQL (PI-LTT) under one
  table; nothing in this codebase reads or models a PI-LTT-specific
  constant set. Every ONFI 5/6 profile this implementation builds is the
  LTT variant.
- **Multiple CA_CE# domains per channel not modeled.** ONFI 6.0 Table 5-2
  permits multiple independent CA_CE# signals per package channel;
  `SCAChannelArbiter` models exactly one shared CA bus and one shared DQ
  bus per MQSim channel, consistent with the existing Conventional
  channel's own single-combined-resource model, which this extends rather
  than redesigns.
- **What IS preserved, verified by direct diff and regression**: the
  legacy NVDDR2 branch (`ONFIChannelNVDDR2.*`/`DeviceParameterSet.*`) is
  unmodified by the SCA timing-correction work — a configuration that
  never states `Flash_Comm_Protocol=NVLPDDR4` produces a byte-identical
  result document to one produced before this feature existed
  (`test_onfi_public_config.py` case A; `test_gc_determinism.py`'s pinned
  hash unchanged). The Conventional profile and the address-cycle/
  packet-count model (§2) are both confirmed untouched by the
  CA-selection-window corrections (§4-6), by direct diff.

## 10. Verification coverage

```sh
cd tests/unit
make check-linked LINKED=test_onfi_timing_profiles      # 149 assertions
make check-linked LINKED=test_sca_channel_arbiter        # 39 assertions
make check-linked LINKED=test_device_parameter_onfi_config
```

`test_onfi_timing_profiles.cpp` pins every Conventional/SCA duration by
hand-summing the cited spec constants — never by re-evaluating the
implementation's own formula (a test that recomputed the formula would
pass against any formula, including a wrong one). `test_sca_channel_arbiter.cpp`
exercises `SCAChannelArbiter` (including the CA selection-window state)
with no simulated clock at all — every timestamp is a literal the test
supplies and checks.

```sh
python3 tests/storage/test_sca_dispatch.py --binary ./MQSim        # 124
python3 tests/storage/test_onfi_public_config.py --binary ./MQSim  # 77
python3 tests/storage/test_t3_physical_config_digest.py --binary ./MQSim  # 30
```

`test_sca_dispatch.py` checks protocol-level consequences of correct
resource arbitration (conservation, no stranding, no duplicate execution,
busy-die/CA-bus guards, equal-timestamp determinism) — never nanosecond
values, which belong in the unit-level files above (this split is a
deliberate, stated convention in the file's own header comment).

**Telling a historical mismatch apart from a new regression.** Never by
assumption:

```sh
git archive <earlier-good-revision> | tar -x -C /scratch/clean-build
(cd /scratch/clean-build && make -j4)
# re-run the SAME failing case against /scratch/clean-build/MQSim
# byte-identical output/hash on BOTH binaries -> pre-existing, not caused by this work
```

This is the method used to confirm that the `kvgen.result_xml_sha256` (KV
fast-gate) and `two_layers.steps_csv_sha256` (MoE) mismatches reproduce
byte-for-byte on a from-source build of the unmodified prior commit —
proving neither is caused by the ONFI timing work, since both fixtures are
legacy `Flash_Comm_Protocol=NVDDR2` configurations that work never
touches — and that the full KV suite's reused-prefix failure predates the
ONFI timing work entirely (see `docs/SUPPORT_AND_LIMITATIONS.md`).

For the full ONFI-specific test evidence table (pass counts per area), see
[`ONFI.md`](ONFI.md)'s "Supported mechanisms and known limitations"
section.
