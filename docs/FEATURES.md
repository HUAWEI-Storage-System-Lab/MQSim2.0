# MQSim 2.0 Feature Documentation

One page per supported capability area: what it is, how to turn it on, what
combinations are and are not qualified, the model's own assumptions, the
statistics it adds, and where a runnable example lives. This is the index;
most entries point to a longer, already-existing feature guide rather than
duplicating it — this file exists so a reader does not have to already know
those documents exist. See `docs/SUPPORT_AND_LIMITATIONS.md` for the exact
tested configuration matrix and the full list of known, non-blocking
defects.

## 1. Conventional NVMe

**What**: multi-queue NVMe host interface (`HostInterfaceNVMe`), carried
forward from MQSim 1.0.
**Config**: `HostInterface_Type=NVME`, `IO_Queue_Depth`, `Queue_Fetch_Size`
(see README.md's parameter reference).
**Supported configs**: the baseline for every other feature below; see
`tests/nvme` (10/10 PASS — write coalescing, DMA QD1/QD8, latency,
multi-device Split-FTL QD4).
**Unsupported combos**: none specific to this feature itself.
**Statistics**: Host.IO_Flow.* (IOPS, bandwidth, response time), per
README.md.
**Example**: `./MQSim -i ssdconfig.xml -w workload.xml` (root-level
fixtures; see `examples/01-basic-nvme/`).

## 2. ONFI Conventional and SCA (NV-LPDDR4 5.0/6.0 timing)

**What**: command/address/data timing for ONFI 5.0/6.0 NV-LPDDR4, both
Conventional and SCA (Smart Command Addressing), alongside the legacy
NVDDR2 timing path.
**Config / supported configs / statistics**: see
`docs/feature-guides/ONFI.md` for the full feature guide and
`docs/feature-guides/ONFI_TIMING_MODEL.md` for every element, equation,
and the tested/compliance matrix.
**Unsupported combos / model assumptions**: see
`docs/feature-guides/ONFI.md`'s "Known limitations" — notably, SCA's
DQ-bus sharing is command-granularity, not true mid-burst preemption (a
deliberate, documented decision, not a defect), and this is a **timing
model only**: no electrical/signal-level or protocol-byte-level emulation,
and **not validated against real NAND silicon** (every constant is spec-
or vendor-default-derived).
**Example**: `examples/07-onfi/onfi5_conventional.xml`,
`onfi6_conventional.xml`, `onfi6_sca.xml`.

## 3. TLC/QLC NAND with one-shot (full-sequence) programming

**What**: native multi-level-cell NAND (`Flash_Technology=TLC|QLC`) with
one-shot programming, which collapses the multi-pass program sequence for a
wordline's page group (3 pages for TLC, 4 for QLC) into a single program
operation, staged via `TSUBase`'s `wordlineWriteBuffers`.
**Config**: `Flash_Technology`, `One_Shot_Programming_Enabled`.
**Supported configs**: see `docs/SUPPORT_AND_LIMITATIONS.md`'s NAND rows;
one-shot interacts with multi-plane/multi-die commands (qualified) and FDP
preconditioning (qualified at tested occupancy points).
**Unsupported combos / model assumptions**: with one-shot **disabled**,
every logical page commits individually as in MQSim 1.0, unchanged. The
one-shot multiplane program-command counters (`Issued_Single_Flash_
Program_CMD`/`Issued_Flash_Multiplane_Program_CMD`) report a scheduling-
dependent single-vs-multiplane split, not a fixed property of a
workload — every request completes correctly in every case; see
`docs/SUPPORT_AND_LIMITATIONS.md` item 5.
**Statistics**: `Issued_Single_Flash_Program_CMD`,
`Issued_Flash_Multiplane_Program_CMD` (see the caveat above).

## 4. pSLC — capacity and fold-back

**What**: a reserved pool of blocks run in single-bit-per-cell ("pseudo-SLC")
mode for faster read/program/erase, with background fold-back reclamation
of still-valid data into native-mode capacity once the pool fills.
**Config / supported configs / statistics / example**: full detail in
`docs/feature-guides/PSLC.md`.
**Unsupported combos**: **ZNS + pSLC is unsupported** — not validated in
combination; do not enable both. The pSLC pool is a **fixed physical
partition** sized at configuration time; it is not dynamically resized at
runtime.
**Important model distinction**: pSLC-mode host writes **bypass native
one-shot assembly entirely** — pSLC is single-bit-per-cell, so there is no
multi-pass page group to collapse. Only pages that **fold back out of**
pSLC into native-mode capacity are written using native programming
semantics (one-shot, if enabled, applies to that fold-back write exactly as
it would to any other native-mode write).

## 5. pSLC — endurance and retirement

**What**: pSLC wear tracking and block retirement under repeated
fold-back/reclaim cycles.
**Config / evidence**: `docs/feature-guides/PSLC.md`.
**Unsupported / known limitation**: `pSLC_Max_Erase_Count` is parsed and
disclosed in `pSLC_Configuration_Provenance` but **not enforced as a
runtime wear ceiling**, and pSLC-mode wear is not tracked distinctly from
native-mode wear — see `docs/feature-guides/PSLC.md`'s own "Known
limitations" and `docs/SUPPORT_AND_LIMITATIONS.md`.
**Also**: `pSLC_Idle_Fold_Enabled` is **parsed but has no effect** on this
release — reclamation triggers only when occupancy crosses the configured
high-watermark; there is no idle-time/background pre-emptive reclamation
mechanism yet. The flag is exposed in the XML schema for forward
compatibility, not because it currently does anything.

## 6. FDP with placement isolation

**What**: NVMe Flexible Data Placement (FDP) lets the host tell the
device, at write time, which logical group a piece of data belongs to,
by attaching a placement hint (a Reclaim Unit Handle, or RUH) to the
write. The device keeps each RUH's writes in its own separate set of
physical blocks, grouped under a Reclaim Group (RG). This matters
because garbage collection has to copy forward any still-valid data in
a block before it can erase and reuse that block: if data with very
different lifetimes (for example, long-lived application data and
short-lived temporary data) is scattered across the same blocks,
garbage collection ends up copying a lot of still-valid data just to
reclaim a little space. By letting the host keep same-lifetime data
together in its own RUH, FDP lets blocks become invalid together,
giving garbage collection less work to do and reducing write
amplification. MQSim models this by routing every write to the
physical blocks its RUH already owns, so that two different RUHs never
share a physical block while their data policy isolation is in effect.
**Config / supported configs**: `tests/storage/test_fdp_preconditioning.py`
(38/38 PASS at 0/30/50/70% occupancy; 99/100% correctly refused, not a
failure).
**Unsupported combos**: this release's tested scope is **a single Reclaim
Group / RUH set per device**, not an exhaustive multi-RG matrix — do not
assume broader multi-RG configurations are qualified.
**Statistics**: per-RUH placement/GC statistics; see
`docs/feature-guides/PSLC.md` for the RUH-ownership model FDP
and pSLC share.

## 7. FDP with pSLC and elastic block ownership

**What**: FDP's per-RUH placement isolation combined with the pSLC pool,
where a RUH's elastic ownership of pSLC/native blocks can shift as pSLC
fills and folds back.
**Config / supported configs / evidence**:
`docs/feature-guides/PSLC.md`'s "FDP-aware pSLC" section (design,
elastic RUH allocation, numerical examples).
**Unsupported combos**: only the FDP+pSLC integration's own qualified
envelope (initial per-RUH isolation) is supported; broader FDP+pSLC
combinations beyond that envelope are unsupported.
**Important model distinction**: elastic RUH ownership changes **which
physical blocks** back a given RUH over time — it does **not** change the
device's maximum host-visible logical address space, which is fixed at
configuration time from the resolved pSLC/native capacity split.

## 8. ZNS (Zoned Namespaces)

**What**: a Zoned Namespace (ZNS) SSD exposes its storage as a set of
independent zones, and requires the host to write within each zone
strictly in increasing offset order, like appending to a log — it does
not allow the host to overwrite an arbitrary logical address the way a
conventional SSD does. The device enforces this ordering itself, and a
zone can only be reclaimed as a whole, by an explicit host-issued
"reset," rather than one page at a time. Because a zone's data is
always written in order and freed all together, the device never has to
guess which pages are still valid when it reclaims space: an entire
reset zone is always fully invalid in one step. This removes the
unpredictable, data-dependent copying that conventional garbage
collection has to do, at the cost of requiring the host (typically a
log-structured file system or a storage engine built for this
interface) to manage its own write ordering and zone lifecycle. MQSim
models zone open (explicit and implicit), in-order zone writes, zone
reset, zone finish, zone append, and multiple host flows writing to
disjoint subsets of zones concurrently, together with the write-
amplification, wear-leveling, and zone-state (`MOR`/`MAR`) statistics
that follow from this model.
**Zone reset issues a real, deferred physical erase.** A zone reset's own
logical completion does not wait for its backing blocks' physical erase:
the zone's blocks are detached from it immediately (so the host sees the
reset complete right away, the same host-visible-immediacy property real
ZNS devices' own asynchronous erase has), but each detached block then
gets a real erase transaction, submitted through the same TSU/PHY/NAND
timing infrastructure conventional GC's own erases use, before it can be
reallocated to any zone. This models real erase cost and wear increment
per reset — not the idealized alternative (returning a reset zone's
blocks straight to the free-block pool with no physical erase
transaction, no NAND timing, and no wear-count increment at all) —
without making the host wait for it. A pending-erase block cannot be
reallocated before its own erase completes
(`tests/unit/test_zns_deferred_physical_erase.cpp`).
**Config / supported configs / statistics / example**: `tests/zns` (25
scenarios, each a self-documenting fixture directory — `A01_boot_minimal_
zns`, `B0*_zone_*`, `C0*_open_close_finish`, `D0*_zone_append`,
`E0*_mor_mar`, `F01_read_written_lba`, `G0*_waf_wear_leveling`,
`H01_multi_flow`, `I01_stats_schema`, `J01_splitftl_fill_zone`), 25/25 PASS.
**Unsupported combos**: **ZNS + pSLC is unsupported** (see §4) — do not
combine `pSLC_Enabled=true` with a ZNS configuration.

## 9. Split-FTL / HostFTL-DeviceFTL

**What**: a DPU-side HostFTL that receives host requests, makes host-side
placement/wear-leveling decisions, and distributes resulting requests
across backend SSDs, each running its own DeviceFTL. See
[`docs/feature-guides/DPU_AND_HOSTFTL.md`](feature-guides/DPU_AND_HOSTFTL.md)
for the component breakdown (`HostFTLBase`/`HostFTLSimple`, `DeviceManager`,
`DataCache`, `DPUHostInterface`).
**Supported configs**: `tests/storage/test_jbof_splitftl_parity.py` (166/166
PASS — WRITE_BACK/WRITE_THROUGH, 1/2/4/6 backends, 0-40% occupancy, mixed
R/W/TRIM); `tests/nvme`'s multi-device Split-FTL QD4 case.
**Comparison against real hardware**: a 1-DPU + 6-backend-SSD simulated
configuration has been compared against real multi-DPU enclosure
measurements as part of this project's private engineering work. That
comparison campaign is not part of this public distribution: an earlier,
incomplete public calibration attempt (previously `validation/splitftl/`)
has been removed, since only 2 of 32 attempted workload points produced a
usable hardware-comparable result and its throughput figures extrapolated
from one simulated DPU slice to a four-DPU enclosure without modeling
multi-DPU contention — not a representative characterization of current
behavior. `examples/08-splitftl-jbof/` remains the public, reproducible
simulation-based characterization of this feature area; it is not a
hardware-validation result, and no public hardware-comparison numbers are
claimed here. Other feature areas in this document may also have
real-hardware comparison work associated with them, privately held — do
not infer from this entry's presence that it is the only one, and do not
infer a feature's hardware fidelity from its presence in this document
without checking the cited evidence directly.

## 10. DPU finite-core computation

**What**: a nonpreemptive, finite-core compute-contention model for DPU-side
request processing (fragment queuing, earliest-available-core selection, no
preemption), shared by Split-FTL and JBOF.
**Config / evidence**: `DPU_Core_Count`,
`DPU_Processing_Time_Per_Fragment_ns` in `DPU_Parameter_Set` (not
`Device_Parameter_Set` — corrected per `docs/CONFIGURATION_REFERENCE.md`'s
source-verified table); full design and correctness-invariant detail in
`docs/feature-guides/DPU_AND_HOSTFTL.md`.
**Unsupported / caveat**: `DPU_Core_Count=0` is byte-identical to omitting
the parameter (confirmed zero-cost/disabled behavior). An independent,
DPU-core-count-**independent** backend-side serialization effect
(~6μs-scale, from shared NAND/transport resource contention, present even
with 1 core) was found and documented as out of this feature's scope — it
is a transport/backend characteristic, not a DPU compute-model defect.

## 11. JBOF / multi-device enclosures and NVMe-oF/RDMA transport timing

**What**: a Just-a-Bunch-Of-Flash (JBOF) enclosure presents multiple
backend SSDs behind a single front-end, so that a host sees one storage
target while the enclosure internally fans requests out across several
physical devices. This models the kind of disaggregated, multi-device
storage box used to scale capacity and throughput beyond what one SSD
can provide, connected to the backend devices over an NVMe-oF/RDMA-style
transport abstraction modeled in `src/communication`.
**Supported configs**: `tests/storage/test_jbof_splitftl_parity.py` (166/166
PASS, shared fixture set with Split-FTL — see §9 for the real-enclosure
comparison note).
**Model assumption**: the NVMe-oF/RDMA transport is modeled as an
aggregate timing abstraction (queueing, serialization, and transfer delay
over the fabric), not a byte-level RDMA verb/queue-pair protocol emulation
— there is no claim of wire-protocol conformance, only of the aggregate
timing effect the transport imposes on request completion.
**Statistics**: shared with Split-FTL (per-backend, per-RUH where FDP is
also enabled).

## 12. KV and MoE AI-workload generators

**Experimental** — This capability is part of ongoing AI-workload
modeling research and remains under active development. Its validation
is incomplete, and its modeling assumptions and interfaces may evolve.
It is not part of the formally qualified core feature set of MQSim 2.0.

**What**: key-value (KvGen/KvSession) and mixture-of-experts (MoE) workload
generators and backend models, built on the same NVMe/Split-FTL/JBOF
backend as every other feature above, for AI-storage research.
**Config / supported configs**: `tests/kv/run_tests.py`,
`tests/moe/run_tests.py`; see `tests/kv/baselines/
kvgen_baseline_provenance.md` for baseline provenance.
**Known characterization-digest drift (not a functional defect)**: two
KV whole-result-XML SHA-256 digests (`kvgen`, `kvsession`) and one MoE
`steps_csv` digest are stale relative to the TSU reentrant-seal ownership
fix's intentional timing change; every functional field (bytes transferred,
commands, request counts) is byte-identical to the recorded baseline — see
`docs/SUPPORT_AND_LIMITATIONS.md` item 2.
**Known pre-existing failure**: `KvGen B/C/E: a reused prefix produces
restore reads` always fails (`Read_Request_Count=0` where the test expects
reads) — confirmed pre-existing on an unmodified baseline that predates
the DPU/HostFTL execution model entirely, unrelated
to any feature in this document; see `docs/SUPPORT_AND_LIMITATIONS.md` item 3.
**Known generator design limitation**: the KvGen generator never issues
real TRIM commands and gates logical-address-space reuse behind a
free-space reserve threshold, so a sufficiently address-churny, high-
occupancy, low-overprovisioning KvGen workload can exhaust physical
capacity and correctly, loudly stall rather than complete — not a
GC/CMT/mapping/scheduling defect; see `docs/SUPPORT_AND_LIMITATIONS.md`
item 11.
**Model fidelity**: KV/MoE workload *shape* (key/request distributions,
expert-routing patterns) is a generator-level characteristic; the backend storage-timing fidelity
for KV/MoE requests is the same NAND/FTL model used by every other feature
in this document, not a separately-validated AI-workload-specific timing
model.

## 13. Garbage collection block-selection policies

**What**: six selectable policies for choosing which full block to
reclaim, set via `GC_Block_Selection_Policy`
(`src/ssd/GCAndWLUnitPageLevel.cpp`). **All six remain selectable in
this release — a deliberate decision, not an oversight** — but only
`RGA` carries comparative correctness/liveness/performance
qualification; see `docs/SUPPORT_AND_LIMITATIONS.md` for the exact
disposition of each.

| Policy | Victim-selection behavior |
|---|---|
| `RGA` | Draws a bounded random sample of `rga_set_size` safe (fully-written, not mid-erase, not the active write frontier) candidate blocks, then picks the one with the most invalid pages among that sample. A correctness fallback exists for the case where the sample misses every eligible block on a plane — see `docs/release/POST_RELEASE_BACKLOG.md`'s own history of this policy. **Qualified** (the only policy with comparative correctness/liveness/performance evidence in this release). |
| `GREEDY` | Exhaustively scans every block on the plane and picks the one with the most invalid pages among all safe, fully-written candidates (not a sample — the actual maximum). **Implemented, not comprehensively qualified this release.** |
| `RANDOM` | Draws uniformly at random until a safe candidate is found (up to one full pass over the plane), with no preference for invalid-page count at all. **Implemented, not comprehensively qualified.** |
| `RANDOM_P` | Same random draw as `RANDOM`, additionally requiring the candidate be fully written (not a partial write frontier). Measured worse than `RGA` on an occ50 fixture in prior investigation (`docs/release/POST_RELEASE_BACKLOG.md` item 3). **Implemented, not comprehensively qualified.** |
| `RANDOM_PP` | Same as `RANDOM_P`, additionally requiring the candidate's invalid-page count meet a configured minimum threshold (`random_pp_threshold`). **Implemented, not comprehensively qualified.** |
| `FIFO` | Selects strictly in block-usage order (the oldest-written safe block), with no regard to invalid-page count. **Implemented, not comprehensively qualified.** |

**Known risk, not yet fixed**: `CheckGcRequired`'s `RANDOM`/`RANDOM_P`/
`RANDOM_PP` candidate-draw loops are bounded to one pass over the
plane's blocks (`repeat++ < block_no_per_plane`) and return whatever
the last draw was if no safe candidate is found in that pass — this is
a different, already-bounded shape than `RGA`'s own previously-flagged
unbounded-loop risk (`docs/release/POST_RELEASE_BACKLOG.md` item 4,
which is specific to RGA's candidate sampling, not these three).
Comparative correctness, liveness, and performance testing for
`GREEDY`/`RANDOM`/`RANDOM_P`/`RANDOM_PP`/`FIFO` is **explicitly
deferred to the post-release backlog**, by release decision — do not
infer qualification for any of them from `RGA`'s own results.

## 14. NVMe logical range deallocation (TRIM)

**What**: a single contiguous logical-range deallocation. The host names
one `(start LBA, sector count)` pair; the device clears the mapping entry
of every LPA the range covers, marks the physical page each one pointed
at invalid, and the request retires immediately without a flash
transaction. Handled once, above both the host interface's cache
managers (`DataCacheManagerBase::handleUserRequestArrivedSignal`), so
every supported caching mode behaves identically — not inside one
specific manager's own dispatch path.
**What this is NOT**: not NVMe Dataset Management. It borrows the DSM
opcode (`0x09`, `NVME_DSM_OPCODE`) and nothing else — exactly one range
per command (no `NR` field, no PRP-addressed range list, no multi-range
deallocate), no attribute bits (`IDR`/`IDW`/`AD`), and deallocated-range
reads are not modeled (MQSim does not simulate page content at all, so a
read of a deallocated range returns whatever a read normally returns —
it does not fault or return a defined pattern). "Single-range logical
deallocation using the DSM opcode" is accurate; "NVMe TRIM support" would
overstate it.
**Config**: no configuration flag — issued as a host request type
(`Host_IO_Request_Type::TRIM`), decoded from trace type code `2`
(`ASCIITraceTrimCode`) or synthesized by a generator.
**Supported configs**: page-level address mapping
(`AddressMappingUnitPageLevel::InvalidateLpa`); `tests/storage/test_nvme_trim.py`
(14 checks — one mapped LPA, a contiguous multi-LPA range, a repeated
deallocate (idempotent), an unmapped LPA, a partially-mapped range,
reading/rewriting a deallocated address, the first/last addressable LBA,
a range ending one sector past the end, a zero-length range, and
exactly-once completion).
**Unsupported combos**: ZNS and Hybrid address mapping both explicitly
refuse a deallocate with a diagnostic rather than silently discarding it
(`AddressMappingUnitZNS`/`AddressMappingUnitHybrid::InvalidateLpa`) — a
zoned namespace reclaims space by resetting a zone, not by deallocating
an LPA. An out-of-range deallocate is refused outright rather than folded
into range the way an out-of-range read/write harmlessly is (folding a
deallocate could destroy data at an address the host never named).
**Statistics**: counted in `Request_Count`, deliberately in neither
`Read_Request_Count` nor `Write_Request_Count` (either would corrupt
that direction's own byte/bandwidth/latency statistics); excluded from
`STAT_transferred_bytes_total` (`Bytes_Transferred`). See
`docs/OUTPUT_REFERENCE.md`.
**Known limitations**: see `docs/SUPPORT_AND_LIMITATIONS.md` items 12-14
— a deallocate racing GC's own movement of the same page is dropped, not
deferred; a dirty `WRITE_CACHE` entry is not purged by a deallocate
(silent no-op at the cache level); and whether an invalidated page
correctly becomes GC-visible as invalid is not demonstrated end-to-end
(a trace-driven workload in this build cannot currently drive the device
to garbage collection at all, for reasons unrelated to TRIM itself).

---

## The six limitations every reader should know before combining features

Restated in one place because they each recur across multiple feature
entries above:

1. **ZNS + pSLC is unsupported.**
2. **FDP + pSLC is supported only within the FDP-aware pSLC integration's
   own initial, per-RUH-isolated tested envelope** — not for arbitrary
   FDP+pSLC combinations.
3. **FDP's tested scope is a single Reclaim Group/RUH set per device.**
4. **`pSLC_Idle_Fold_Enabled` is parsed but has no effect** — only
   occupancy-crossing-the-high-watermark triggers pSLC reclamation.
5. **The pSLC pool is a fixed physical partition**, sized at configuration
   time, never dynamically resized at runtime.
6. **Elastic RUH ownership (§7) changes which physical blocks back a RUH,
   never the device's maximum logical address space.**

And one modeling distinction worth repeating: **pSLC-mode writes bypass
native one-shot assembly** entirely (single-bit-per-cell has no multi-pass
sequence to collapse); only writes that fold back out of pSLC into
native-mode capacity use native one-shot programming semantics, where
enabled.
