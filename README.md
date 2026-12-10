# MQSim 2.0

**MQSim 2.0** is a discrete-event C++17 simulator of modern NVMe/SATA
SSDs and the storage systems built from them — from a single
direct-attached device to a DPU-based, multi-backend, disaggregated
enclosure. It is a research simulator, not a certified or
hardware-validated storage product; see §4 below before drawing
conclusions from any run.

> **New here? Start with [`docs/USER_GUIDE.md`](docs/USER_GUIDE.md).**
> It is the single entry point for building, running, configuring, and
> interpreting the output of this release. This README is an overview
> and index, not a substitute for it.

> **Release: 2.0.0 (stable).** See
> [`CHANGELOG.md`](CHANGELOG.md)
> for what changed since `2.0.0-beta.1` and
> [`docs/SUPPORT_AND_LIMITATIONS.md`](docs/SUPPORT_AND_LIMITATIONS.md)
> for the exact, current tested configuration matrix.

## 1. Project overview and relationship to MQSim 1.0

MQSim was introduced at USENIX FAST 2018 as a device-centric simulator
of a single multi-queue NVMe or SATA SSD: host interface, DRAM data
cache, FTL (address mapping, GC/wear-leveling, flash block management,
transaction scheduling), and a conventional (SLC/MLC) NAND backend.

MQSim 2.0 keeps that same core discrete-event engine and extends it in
two directions: deeper, more current media and protocol fidelity for a
single device, and a composable model of the storage *system* a device
now sits inside — DPU-offloaded flash management, multi-backend
enclosures, and a fabric transport connecting them. A standalone-SSD
configuration remains **structurally** backward-compatible with
MQSim 1.0 workflows, with two behavioral exceptions: the data-cache
mechanism is now `SIMPLE`-only (`ADVANCED` is retired) and address
mapping is now `PAGE_LEVEL`-only (`HYBRID` is rejected) — see §4 for
both, and §2 of [`docs/USER_GUIDE.md`](docs/USER_GUIDE.md) for the
complete itemized list of what changed under the same engine.

## 2. MQSim 2.0 contributions and major capabilities

- **Zoned Namespaces (ZNS)** and **Flexible Data Placement (FDP)** host
  interfaces.
- **ONFI 5.0/6.0 NV-LPDDR4 timing**, both Conventional and SCA (Smart
  Command Addressing), alongside the legacy NVDDR2 timing path.
- **TLC/QLC one-shot (full-sequence) programming**, collapsing the
  native multi-pass program sequence into one operation per wordline
  group.
- **pSLC (pseudo-SLC)**: a reserved fast-mode block pool with
  background fold-back reclamation, including FDP-aware integration
  with per-RUH elastic block ownership.
- **Split-FTL / HostFTL-DeviceFTL**: a DPU-resident host-side FTL
  (placement, wear-leveling decisions) distributing requests across
  backend SSDs, each still running its own device-side FTL; a
  finite-core DPU compute-contention model; and **JBOF**
  (multi-backend-SSD) enclosures reachable over an NVMe-oF/RDMA-style
  transport abstraction.
- **KV-cache and Mixture-of-Experts (MoE) workload generators**,
  built on the same backend as every other feature above, for
  AI-inference-storage research. **Experimental** — This capability is
  part of ongoing AI-workload modeling research and remains under
  active development. Its validation is incomplete, and its modeling
  assumptions and interfaces may evolve. It is not part of the formally
  qualified core feature set of MQSim 2.0.
- A large internal **C++17 modernization** (directory/namespace
  reorganization, ownership idioms, circular-dependency removal) — see
  `docs/ARCHITECTURE.md`.

Each item above has its own detailed entry — configuration surface,
supported configurations, explicit non-goals, and model assumptions —
in [`docs/FEATURES.md`](docs/FEATURES.md); none of that detail is
repeated here. `DataCacheManagerFlashAdvanced` and
`AddressMappingUnitHybrid`, both present in MQSim 1.0, are carried
forward in source but are decommissioned/incomplete respectively in
this release (§4).

## 3. Architecture and supported deployment models

```mermaid
flowchart TD
    H["Host(s)<br/>workload generators: Synthetic, Trace-based, ZNS,<br/>Multi-Producer, KV-Gen / MoE"]

    subgraph SA["Standalone SSD — SingleSSD"]
        HI_SA["Host Interface<br/>HostInterfaceNVMe / HostInterfaceSATA"]
        FTL_SA["Device FTL<br/>Address Mapping + CMT, GC/WL,<br/>Flash Block Manager, TSU"]
        NAND_SA["NAND Backend<br/>Channels → Chips → Dies →<br/>Planes → Blocks → Pages"]
        HI_SA --> FTL_SA --> NAND_SA
    end

    subgraph SPLIT["Split-FTL / JBOF — SplitFTLSimple, JBOF"]
        HI_DPU["DPU Host Interface<br/>DPUHostInterface (NVMe)"]
        HOSTFTL["HostFTL<br/>per-request backend placement"]
        DCACHE["DPU Data Cache<br/>request coalescing / merge buffering"]
        DEVMGR["Device Manager<br/>backend NVMe queues"]
        B1["Backend SSD 1<br/>own Device FTL + NAND Backend"]
        B2["Backend SSD 2<br/>own Device FTL + NAND Backend"]
        B3["Backend SSD N<br/>own Device FTL + NAND Backend"]
        HI_DPU --> HOSTFTL --> DCACHE --> DEVMGR
        DEVMGR -->|PCIe / RDMA transport| B1
        DEVMGR -->|PCIe / RDMA transport| B2
        DEVMGR -->|PCIe / RDMA transport| B3
    end

    BUILD["Storage Subsystem Builder<br/>construction-time factory only —<br/>assembles one topology once, before simulation starts;<br/>not part of the runtime I/O path"]

    H -->|NVMe or SATA| HI_SA
    H -->|NVMe| HI_DPU
    BUILD -.->|constructs| SA
    BUILD -.->|constructs| SPLIT
```

Each backend SSD in the Split-FTL/JBOF model is an ordinary,
unmodified `SSDDevice` — the identical device-side FTL and NAND backend
shown for the standalone model, independently instantiated per backend,
not a shared or simplified stand-in. The dotted arrows mark what the
`StorageSubsystemBuilder` factory does: it assembles exactly one of
these topologies once, before the simulation starts, and is never
re-entered while requests are flowing — it is a construction mechanism,
not a stage host I/O passes through.

Three deployment topologies share the same device and media models,
selected by `StorageType`/`Storage_Subsystem_Parameter_Set`:

| Topology | What it models | Notes |
|---|---|---|
| **SingleSSD** | One standalone, direct-attached SSD. Skips the HostFTL/DPU layer entirely. | Structurally backward-compatible with MQSim 1.0 workflows — except `Caching_Mechanism=ADVANCED` and `Address_Mapping=HYBRID` are now rejected outright (§4): an old config using either fails explicitly rather than silently degrading. |
| **SplitFTLSimple** | One DPU-resident HostFTL in front of one or more backend SSDs, each with its own device-side FTL. | Shares its implementation with JBOF below — the only difference is a display label, not the model. |
| **JBOF** | A multi-backend-SSD enclosure reachable over an NVMe-oF/RDMA-style transport. | Transport is an aggregate timing abstraction (queueing/serialization/transfer delay), not a byte-level RDMA protocol emulation. |

See [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for the full,
source-checked component breakdown and
[`docs/CONFIGURATION_REFERENCE.md`](docs/CONFIGURATION_REFERENCE.md)/
[`docs/OUTPUT_REFERENCE.md`](docs/OUTPUT_REFERENCE.md) for every input
and output this diagram's components expose.

## 4. Supported configurations and limitations

**Implemented** means a runtime consumer reads a parameter and its
value visibly affects simulated behavior. **Qualified** means a named
regression suite actually exercises and checks that behavior.
Implemented does not imply qualified, and qualified does not imply
hardware-validated. Separate real-hardware comparison work exists for
some feature areas as this project's private engineering work (see the
Split-FTL/JBOF row below for an example) and is not part of this public
distribution; its absence from a row below is not evidence that no such
work exists for that area.
Full detail:
[`docs/FEATURES.md`](docs/FEATURES.md) and
[`docs/SUPPORT_AND_LIMITATIONS.md`](docs/SUPPORT_AND_LIMITATIONS.md).

| Area | Status |
|---|---|
| Data cache (`Caching_Mechanism`) | **`SIMPLE` is the only supported mechanism and its default.** `ADVANCED` (`DataCacheManagerFlashAdvanced`) is explicitly rejected — retired from supported configurations, not merely undocumented. |
| Address mapping (`Address_Mapping`) | **`PAGE_LEVEL` is the only supported mapping.** `HYBRID` (`AddressMappingUnitHybrid`) is explicitly rejected — incomplete by design, not a regression. |
| Zero-capacity data cache (`Data_Cache_Capacity=0`) | **Conditionally valid**: accepted when every stream's caching mode is `TURNED_OFF`; rejected with a named diagnostic if any stream is `WRITE_CACHE` and the resulting cache (or, under equal partitioning, any one stream's share of it) would have zero usable pages. |
| GC block-selection policy (`GC_Block_Selection_Policy`) | **All six policies remain selectable**: `RGA`, `GREEDY`, `RANDOM`, `RANDOM_P`, `RANDOM_PP`, `FIFO`. Only `RGA` has comparative correctness/liveness/performance qualification in this release — the other five are implemented and selectable but **not** comparatively qualified; this is a deliberate release decision, not an oversight. |
| ONFI 5.0/6.0 (Conventional and SCA) | Implemented and qualified, alongside the legacy NVDDR2 timing path (unchanged). |
| FDP, ZNS, pSLC, one-shot programming | Each implemented and qualified independently. **Not every combination is supported**: ZNS+pSLC is unsupported; FDP+pSLC is supported only within the FDP-aware pSLC integration's own initial, per-RUH-isolated tested envelope; FDP's own tested scope is a single Reclaim Group/RUH set per device. |
| Split-FTL / HostFTL, DPU, JBOF | Implemented and qualified (166/166 on the dedicated parity suite, exact behavioral/regression results). Comparison against a real multi-DPU, multi-SSD enclosure also exists as private engineering work; see `docs/FEATURES.md` §9 for what is and is not claimed publicly about it. `examples/08-splitftl-jbof/` is the public, reproducible simulation-based characterization — not a hardware-validation result. |
| KV and MoE AI-storage workloads | **Experimental.** See the notice below the table for what this status means and what is currently known about this area. |

> **KV and MoE are experimental.** This capability is part of ongoing
> AI-workload modeling research and remains under active development.
> Its validation is incomplete, and its modeling assumptions and
> interfaces may evolve: treat any result produced with it as a
> preliminary research signal, not as a qualified measurement. It is
> implemented and exercised by dedicated regression suites, but it is
> excluded from this release's mandatory core qualification.
>
> Two specific, already-understood gaps are worth knowing about if you
> work in this area. First, a small number of KV/MoE result digests are
> known to differ from their recorded baseline for a reason that has
> already been identified and is not a functional defect: every
> individual field that actually describes simulated behavior is
> byte-identical to the baseline, and only the whole-document hash
> differs (`docs/SUPPORT_AND_LIMITATIONS.md` item 2). Second, two
> separate, still-open characteristics of the experimental KV generator
> remain unresolved: a reused prompt prefix sometimes reports zero
> "restore" reads where the test expects at least one, and the root
> cause has not yet been identified (item 3); and because the generator
> never issues a real TRIM command and only allows logical-address reuse
> once a reserve threshold is crossed, a workload that churns addresses
> heavily at high occupancy and low overprovisioning can exhaust
> physical capacity and correctly stall rather than complete (item 11).
> Both are open characteristics of the experimental generator to be
> aware of, not resolved defects to rely on being fixed.

**Other known, non-blocking limitations** are written up in full in
`docs/SUPPORT_AND_LIMITATIONS.md`. In summary:

- `pSLC_Idle_Fold_Enabled` is parsed from the configuration but has no
  effect on simulated behavior yet.
- The pSLC pool's size is a fixed physical partition decided at
  configuration time; it is never resized while the simulation runs.
- On a stream configured with `WRITE_CACHE`, deallocating (TRIM) data
  that is still sitting in the not-yet-written dirty cache is a silent
  no-op: the cached data is not purged, a read issued before the data is
  evicted returns the old value unchanged, and the data is still written
  to flash later exactly as if the deallocate had never happened. This
  has been measured directly, not merely suspected; see
  `docs/SUPPORT_AND_LIMITATIONS.md` item 12 for the reproduction and the
  precise scope of what it does and does not affect before relying on
  this behavior either way.
- Two further capacity limits tied to GC liveness and device occupancy
  are documented in items 8 and 11 of the same file. They are
  mechanistically different from each other, and both are correctly
  detected by the simulator (it reports a stall loudly rather than
  losing data silently) rather than being defects in themselves.

**Do not infer support for an untested configuration point** (an
occupancy level, a GC policy, a feature combination) from a nearby
tested one.

## 5. Build instructions

- **OS**: developed for macOS and Linux; this release's core
  regression is qualified on both platforms (arm64). Linux sanitizer
  (ASan/UBSan/LeakSanitizer) qualification is also complete; macOS
  sanitizer qualification is not performed, blocked by a toolchain
  limitation unrelated to MQSim. Linux x86-64 is not independently
  qualified (no such environment was available). See
  [`docs/BUILD_AND_TESTING.md`](docs/BUILD_AND_TESTING.md#2-supported-and-qualified-platforms)
  for the full matrix. A Windows build via `MQSim.sln`/`MQSim.vcxproj`
  (Visual Studio 2017+) is also provided but is not part of this
  release's own regression qualification.
- **Compiler**: a C++17 compiler — built and qualified with Apple Clang
  (macOS) and GCC (Linux), both with
  `-std=c++17 -Wall -Wextra -Wpedantic`, zero warnings.
- **Build tool**: GNU Make (the top-level `Makefile`; no CMake/Bazel).
- **Dependencies**: none external. `src/utils/rapidxml` is a
  header-only XML parser vendored directly into the tree; `kvgen`/
  `kvgen/moe` are first-party code included directly in this tree. No
  package manager, no submodule, no network access required to build.
- **Python 3** is only needed to run the `tests/` suites, not to build
  or run the simulator itself.

```bash
$ make                 # builds ./MQSim
$ make clean           # removes build/ and the MQSim binary
$ make stale-check     # verifies build artifacts match current sources
$ make help            # lists every public build/test target
```

`make` is parallel-build-safe (`make -j4`, etc.). On Windows: open
`MQSim.sln` in Visual Studio 2017+, set the Solution Configuration to
**Release**, and build.

### Running the test suites

```bash
$ make test                      # mandatory CORE regression (unit+NVMe+ZNS+storage) -- required to pass
$ make test-examples             # the 12 qualified core research examples, each one's own semantics
$ make test-examples-reference   # explicit only: exact numeric match against each example's committed results.csv
$ make test-experimental         # KV + MoE qualification (EXPERIMENTAL -- known outstanding failures)
$ make test-all                  # everything; may legitimately fail on known experimental issues
```

Full reference, including every individual suite target (`test-unit`,
`test-nvme`, `test-zns`, `test-storage`, `test-sanitize`), core-vs-experimental
classification, known outstanding findings, and sanitizer-build isolation:
[`docs/BUILD_AND_TESTING.md`](docs/BUILD_AND_TESTING.md). What
`make test-examples`'s own semantic checks establish per example, versus
what `make test-examples-reference`'s numeric comparison establishes, and
why they're two separate layers:
[`docs/EXAMPLE_VERIFICATION.md`](docs/EXAMPLE_VERIFICATION.md).

## 6. Quickstart

```bash
$ make
$ ./MQSim -i ssdconfig.xml -w workload.xml
```

Both arguments are required. If either XML file does not already
exist, MQSim writes a sample file at that path instead of running, so
you can inspect/edit a real starting point. A successful run prints,
per I/O flow, a line of the shape:

```text
Flow Host.IO_Flow.Synth.No_0 - total requests generated: 1000000 total requests serviced:1000000
```

and writes a result document next to the workload file, named
`<workload_file_stem>_scenario_<N>.xml`. **Run from a scratch/output
directory, not the repository root** — the root-level `ssdconfig.xml`/
`workload.xml` are tracked example fixtures; running them in place
writes a result file next to them, which then shows up as an
unintended working-tree change.

**Memory requirements.** Peak memory scales with device geometry (the
page-level address-mapping table's own size), not uniformly across
configurations. Several of the heavier canonical examples (§7) have been
measured at close to 3.5 GiB peak RSS on macOS and reported to fail
outright in a ~3.9 GB-limited Linux VM — a practical budget of **at least
6–8 GB of available RAM**, not just a nominal 4 GB machine, is recommended
before running the full example suite. See
[`docs/BUILD_AND_TESTING.md` §10a](docs/BUILD_AND_TESTING.md#10a-memory-requirements)
for the measured, per-example figures and which are and are not affected.

## 7. Runnable examples

Fourteen canonical, independently-verified examples, each with its own
exact command and actual verified output — see
[`examples/`](examples/README.md) for the full index and a narrative
walkthrough of each. Examples 01-08 and 11-14 depend only on core storage mechanisms
and are run by `make test-examples`; 09-10 depend on the **experimental**
KV/MoE workload framework (§2, §4) and are run separately by
`make test-experimental`.

| Directory | Description | Feature area |
|---|---|---|
| [01-basic-nvme](examples/01-basic-nvme/) | Basic NVMe SSD | Conventional NVMe, QLC |
| [02-nand-technologies](examples/02-nand-technologies/) | SLC/TLC/QLC comparison | NAND technology |
| [03-one-shot-programming](examples/03-one-shot-programming/) | One-shot on/off | Full-sequence programming |
| [04-pslc](examples/04-pslc/) | pSLC pool | pSLC capacity and feasibility |
| [05-fdp](examples/05-fdp/) | FDP-enabled device | Flexible Data Placement |
| [06-zns](examples/06-zns/) | Fill one zone | Zoned Namespaces |
| [07-onfi](examples/07-onfi/) | ONFI SCA | ONFI 6.0 Smart Command Addressing |
| [08-splitftl-jbof](examples/08-splitftl-jbof/) | 1 vs. 4 backend SSDs | Split-FTL/JBOF backend scaling vs. DPU compute constraint |
| [09-kv-cache](examples/09-kv-cache/) | KV cache trace | **Experimental** — KV AI-storage workload |
| [10-moe](examples/10-moe/) | MoE serving trace | **Experimental** — Mixture-of-Experts AI-storage workload |
| [11-warp-fig5](examples/11-warp-fig5/) | FDP placement under invalidation stress | WARP (FAST'26) Figure 5 analog — FDP write-amplification reduction |
| [12-pslc-conventional](examples/12-pslc-conventional/) | Conventional pSLC caching and fold-back | IPS (IEEE NAS'24) Figure 5(a) analog — conventional baseline only, not the paper's own mechanism |
| [13-warp-fig4](examples/13-warp-fig4/) | Write amplification under a sequential/random write mix | WARP (FAST'26) Figure 4(b-d) analog — multi-producer FDP |
| [14-zlfs-fig1](examples/14-zlfs-fig1/) | Zone count and NAND parallelism | Z-LFS (USENIX ATC'25) Figure 1 analog — ZNS parallelism scaling |

## 8. Configuration and output documentation

[`docs/CONFIGURATION_REFERENCE.md`](docs/CONFIGURATION_REFERENCE.md)
and [`docs/OUTPUT_REFERENCE.md`](docs/OUTPUT_REFERENCE.md) are the
complete, source-derived references for every input XML parameter and
every output field this release produces — exact XML name, parent
element, type, default, unit, accepted values, dependencies, and
implementation status for inputs; exact name/path, unit, scope, and
meaning for outputs. They supersede any parameter list that may appear
in an older document; this README does not duplicate their content.
The research literature previously cited inline alongside that
parameter-by-parameter prose (GC policies, the out-of-order scheduler,
plane allocation, the trace format) is preserved in
[`docs/REFERENCES.md`](docs/REFERENCES.md).

## 9. Research publications and citation information

### MQSim 2.0

Presented at **HotStorage '26** (the 18th ACM Workshop on Hot Topics in
Storage and File Systems), Prague, Czech Republic, September 28–29,
2026 — Session 5: Disaggregated and Distributed:

> **MQSim 2.0: A Framework for Realistic Studies of AI-Era SSDs and
> Disaggregated Storage**
> Arash Tavakkol¹, Xin Huang², Xinlei Jia², Longfei Luo², Jiaquan Zhang²,
> Shai Bergman¹, Ji Zhang²
> ¹ Huawei Technologies Switzerland AG, Switzerland
> ² Huawei Technologies Co., Ltd., China
> HotStorage '26. DOI: [10.1145/3837053.3837342](https://doi.org/10.1145/3837053.3837342)

The seven-author list and affiliations above are verified against the
official HotStorage '26 program listing. [Read the paper (ACM DL, DOI
link above)](https://doi.org/10.1145/3837053.3837342) ·
[Slides (official, PDF)](https://www.hotstorage.org/2026/slides/MQSim2.pdf)

### Original MQSim (FAST 2018)

MQSim 2.0 is a derivative of the original MQSim, introduced at USENIX
FAST 2018:

> **MQSim: A Framework for Enabling Realistic Studies of Modern
> Multi-Queue SSD Devices**
> Arash Tavakkol, Juan Gómez-Luna, Mohammad Sadrosadati, Saugata Ghose,
> Onur Mutlu
> FAST 2018, pp. 49–66.
> [Read the paper](https://people.inf.ethz.ch/omutlu/pub/MQSim-SSD-simulation-framework_fast18.pdf)

## 10. MQSim 2.0 presentation and other resources

- **[HotStorage '26 talk slides (official, PDF)](https://www.hotstorage.org/2026/slides/MQSim2.pdf)**
  — hosted on the conference's own site; the canonical, already-public
  version of the talk. The editable source (PPTX, with presenter speaker
  notes) is kept in this project's private engineering archive, not in
  this public distribution.

**MQSim 1.0 resources**: slides
([pptx](https://people.inf.ethz.ch/omutlu/pub/MQSim-SSD-simulation-framework_fast18-talk.pptx),
[pdf](https://people.inf.ethz.ch/omutlu/pub/MQSim-SSD-simulation-framework_fast18-talk.pdf))
and a recorded talk,
["Introduction to MQSim"](http://www.youtube.com/watch?v=d40ekgmjM98),
from the
["Understanding and Designing Modern NAND Flash-Based Solid-State
Drives (SSDs)"](https://safari.ethz.ch/projects_and_seminars/spring2022/doku.php?id=modern_ssds)
course.

## 11. Contributing, license, and acknowledgments

**Contributing**: if you are modifying MQSim 2.0 itself rather than
just configuring and running it, start with §13 of
[`docs/USER_GUIDE.md`](docs/USER_GUIDE.md), which points to the
architecture and coding-conventions documentation.

**License**: MQSim 2.0 is released under the MIT License — see
[`LICENSE`](LICENSE). The original MQSim's copyright notice (SAFARI
Research Group at ETH Zurich University, 2018) is preserved alongside
the new material added since. The vendored `rapidxml` library is
separately licensed by its own author — see
[`src/utils/rapidxml/license.txt`](src/utils/rapidxml/license.txt).

**Acknowledgments**: the original MQSim (SAFARI Research Group, ETH
Zurich) for the simulation framework this release builds on; the
MQSim 2.0 HotStorage '26 paper's co-authors (§9) for the AI-era
SSD/disaggregated-storage extensions described throughout this
document.
