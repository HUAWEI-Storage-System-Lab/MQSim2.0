# MQSim 2.0 Canonical Examples

Fourteen runnable examples, each demonstrating one storage mechanism with a
real simulation run: an actual figure generated from an actual `results.csv`,
not an illustration. Every example's own `README.md` states the exact
command, the real measured numbers, a reproduction section with the exact
binary hash used, and known limitations — nothing here is hand-entered or
fabricated. See [`EXPERIMENT_METHODOLOGY.md`](EXPERIMENT_METHODOLOGY.md) for
the conventions (units, seeds, how a result is produced) every example below
follows, so none of them have to restate it.

Examples 09 and 10 depend on the **experimental** KV/MoE AI-workload
framework (`docs/FEATURES.md` §12) — their validation is incomplete and
their interfaces may change. Every other example below exercises a core,
qualified storage mechanism.

**Memory requirements.** Several of the heavier examples below (01, 02,
03, 07, 10) have been measured at close to 3.5 GiB peak RSS on macOS and
reported to fail in a ~3.9 GB-limited Linux VM — plan for at least 6–8 GB
of available RAM before running the full suite, not a nominal 4 GB
machine. See
[`../docs/BUILD_AND_TESTING.md` §10a](../docs/BUILD_AND_TESTING.md#10a-memory-requirements)
for the measured, per-example figures.

## 1. SSD fundamentals and flash technologies

### [01 — Basic NVMe SSD: Queue-Depth Sweep](01-basic-nvme/)
*How far does throughput scale with concurrency before latency takes over?*

![Queue-depth sweep](01-basic-nvme/queue_depth_sweep.png)

- IOPS rises through queue depth 128, peaks at **419,649 IOPS** (QD256), and
  is flat — not rising — all the way through QD1024.
- Device response time keeps climbing the entire time, and accelerates once
  IOPS stops rising: the device is queue-saturated well before latency
  blows up.

### [02 — SLC/TLC/QLC Comparison](02-nand-technologies/)
*Do a NAND technology's own per-pass timing differences actually show up at the device level — for every metric?*

![Latency by NAND technology](02-nand-technologies/latency_by_technology.png)

- Read latency tracks the cited per-pass read time exactly: **53.9 µs (SLC)
  → 97.1 µs (TLC) → 127.5 µs (QLC)**.
- Write latency (**68.7 µs → 228.6 µs → 360.4 µs**) is technology-sensitive
  too, but through a different mechanism: finite write-staging buffer
  admission backpressure, not direct NAND program-latency acknowledgment.
  The statistic that directly isolates physical NAND program time
  (`Average_Write_Transaction_Execution_Time`) shows the expected
  monotonic spread (800 ns → 2,726 ns → 4,361 ns).

### [03 — One-Shot Programming On/Off](03-one-shot-programming/)
*Collapsing a four-pass wordline program into one command changes how many commands are issued — does it change the actual work done?*

![One-shot comparison](03-one-shot-programming/one_shot_comparison.png)

- One-shot programming cuts program **commands** 3.27:1 (8,724 vs. 28,497)
  while the underlying **page-program transactions** are identical (35,061
  both sides), and write latency is roughly half with one-shot on
  (10,718 µs vs. 22,252 µs), robust across three tested seeds.

### [04 — pSLC Pool: Burst vs. Sustained](04-pslc/)
*Does pSLC's fast-write advantage survive once the pool fills and has to fold back?*

![pSLC write latency and IOPS](04-pslc/pslc_latency_iops.png)

- **Not the expected direction**: pSLC is slower than pSLC-off in both
  regimes tested (burst: 2,731.6 µs vs. 2,007.8 µs; sustained: 16,333.4 µs
  vs. 21,887.3 µs).
- In the sustained run, 898 fold-back reclamations move 10,983 pages out of
  the cache — a traceable, measured cost, not an unexplained regression.

## 2. Modern storage interfaces and architectures

### [05 — FDP-Enabled Device: Shared vs. Distinct Placement](05-fdp/)
*Do FDP placement hints actually reduce garbage collection's own page movement?*

![FDP comparison](05-fdp/fdp_comparison.png)

- At the committed seed pair, giving two write streams distinct
  reclaim-unit handles *raises* GC page movement, from 1,413 to 1,533
  (WAF 1.177 → 1.192), with identical host write volume on both sides
  (7,976 transactions) — the opposite of the directionally-expected
  result. **This direction holds consistently across three tested seed
  pairs** (distinct RUH always the higher-WAF, slower-latency side) — see
  the example's own README for the full table and a plausible mechanism
  (per-handle write-frontier bookkeeping overhead).

### [06 — Fill One Zone: ZNS vs. Conventional](06-zns/)
*Does writing sequentially into host-managed zones actually eliminate garbage collection?*

![Conventional (FDP-enabled) vs. ZNS](06-zns/zns_vs_conventional.png)

- ZNS runs **zero** GC executions and hits exactly WAF 1.000 via genuinely
  physical scripted writes (`Zone_Mgmt_Script_Physical_Writes=true`), even
  under sustained reuse pressure — the same zone is filled, reset, and
  refilled three separate times, not touched once into empty capacity, with
  each reset now issuing a real physical erase (12 multiplane erase
  commands); the FDP-enabled conventional baseline still runs 87 GC
  executions (WAF 1.022) for the same logical write volume — host-managed
  sequential writes with explicit resets simply leave GC nothing to
  reclaim. A second, non-FDP conventional baseline (same geometry,
  workload, and seed) shows that this GC pressure is specific to FDP's own
  block-management policy, not a generic property of conventional random
  overwrites: it reaches WAF 1.000 too, without any zone management at
  all.

### [07 — ONFI Smart Command Addressing](07-onfi/)
*Where does sharing the DQ bus at command granularity actually help?*

![ONFI SCA vs. Conventional](07-onfi/onfi_comparison.png)

- Across all 8 tested geometry/queue-depth combinations — including the one
  chosen specifically to favor it — SCA produced the **identical
  whole-microsecond device response time** to Conventional addressing (the
  underlying simulations are not identical — see the example's own README
  for the full result documents' actual differences). A clean negative
  result, not a null run: see the example's own README for why.

### [08 — JBOF (Split-FTL) Backend Scaling vs. DPU Compute](08-splitftl-jbof/)
*Does a compute-constrained DPU cap throughput scaling that flash parallelism alone would otherwise deliver?*

![Backend scaling](08-splitftl-jbof/backend_scaling.png)

- Uncapped, scaling 1→4 backends gives a 3.69× IOPS increase (33,210 →
  122,550).
- Capped at a fixed 2-core DPU budget, 1 and 4 backends produce **exactly**
  the same IOPS (14,268.8) — confirmed by `Fragments_Queued_For_Core` jumping
  identically to 7,003 in both capped runs: the DPU's own compute budget,
  not backend count, is the binding constraint.

## 3. Experimental AI storage workloads

### [09 — KV-Cache Trace](09-kv-cache/) — Experimental
*How much of a real LLM-serving trace's prefix-reuse opportunity does a bounded KV cache actually capture?*

![KV-cache sweep](09-kv-cache/kv_cache_sweep.png)

- Zero cache hits across every tested replay depth — not because the trace
  never repeats content (one shared prompt prefix recurs in every request),
  but because that prefix doesn't survive long enough in a 1 GB cache
  before the next request looks for it.

### [10 — MoE Serving Trace](10-moe/) — Experimental
*As a GPU-side expert cache grows, does the SSD-fetch latency it's avoiding actually improve — or does the cache just avoid it more often?*

![Cache capacity sweep](10-moe/cache_capacity_sweep.png)

- GPU hit ratio rises monotonically from 0% to 90.1% as cache capacity grows
  from 64 to 1,664 experts.
- Mean per-fetch latency stays essentially flat (4,945,129–4,945,276 ns, a
  0.003% spread) at every capacity — the step-time improvement comes from
  fetching less often, not from each fetch getting faster.

## 4. Research-inspired case studies

Each example below packages an already-regenerated simulation study inspired
by a published storage-systems result, stating plainly which paper and
figure inspired it and that it is a simulation study, not a hardware
reproduction. The full research framing (motivation, paper-to-mechanism
mapping, limitations) lives in each example's own README; this page shows
only the headline figure and finding.

### [11 — FDP Placement Under Invalidation Stress](11-warp-fig5/)
*Inspired by WARP (Song et al., FAST 2026), Figure 5.*

![Quick demonstration: WAF and per-handle GC attribution](11-warp-fig5/quick_demo.png)

- The full reference campaign (`reference_campaign/`) shows FDP's
  placement advantage shrinking from ~5% WAF reduction at 128 blocks/plane
  to a small, seed-dependent ~0.2% at 512 blocks/plane, as a fixed physical
  reservation becomes a steadily smaller share of total capacity.

### [12 — Conventional pSLC Caching and Fold-Back](12-pslc-conventional/)
*Inspired by Figure 5(a) of "In-place Switch" (Yang et al., IEEE NAS 2024) — the conventional baseline only, not the paper's own in-place mechanism.*

![pSLC write breakdown and overhead](12-pslc-conventional/pslc_writebreakdown_overhead.png)

- A single 6,000-request run exercises all three regimes at once: 2,974
  writes served from the pSLC cache, 2 bypassing it to native capacity,
  and 148 fold-back reclamations moving 1,794 pages. Across the full
  write-volume sweep (up to 30,000 requests), bypass stays negligible
  (0–2 writes) throughout — fold-back keeps pace with sustained write
  pressure well enough that the cache almost never needs to bypass to
  native capacity in the volumes tested.

### [13 — Write Amplification Under a Sequential/Random Write Mix](13-warp-fig4/)
*Inspired by WARP (Song et al., FAST 2026), Figure 4(b-d).*

![Write amplification vs. capacity proportion](13-warp-fig4/waf_vs_capacity_proportion.png)

- At 12× written volume, the FDP/NoFDP WAF gap is widest when the two
  streams get the most unequal capacity share (90:10 split: 1.009 vs.
  1.438, a 0.429 gap) and narrowest at an even split (50:50: 0.041 gap) —
  concentrating one stream's churn into a smaller physical region makes
  placement matter more, not less.

### [14 — Zone Count and NAND Parallelism](14-zlfs-fig1/)
*Inspired by Z-LFS (Hwang et al., USENIX ATC 2025), Figure 1.*

![Throughput vs. number of concurrently-active zones](14-zlfs-fig1/throughput_vs_zone_count.png)

- Under this example's single-flow sequential-zone-traversal workload,
  only large-request (2 MiB) writes and 128 KiB reads rise strongly with
  active zone count (to ~597 MB/s and ~514 MB/s respectively); small-
  request (4 KiB/128 KiB) writes plateau far lower (~78–80 MB/s), and
  4 KiB reads stay essentially flat. A separate, genuinely independent
  concurrent-flow workload (one flow per zone, a fixed aggregate host
  queue depth split evenly across however many are active) shows the
  device's real parallelism ceiling is much higher than the sequential
  sweep's low write plateau suggests: 4 KiB writes reach 634 MB/s and
  scale almost perfectly linearly with zone count up to 16 (this
  device's channel count), and 4 KiB reads scale linearly through 8
  zones before saturating at 8.6× by 16 zones. A companion topology
  comparison shows the same contrast: under the sequential sweep, two
  device topologies with the same total die count now report *identical*
  bandwidth (something other than channel/chip parallelism is the
  binding constraint there); under genuine concurrency, the same
  comparison shows topology B (more chips, fewer dies per chip) reaching
  roughly double topology A's throughput — a real, chip-topology-driven
  effect, visible only when literal concurrency is used to measure it.
  See the example's own README for the full account of what changed and
  what remains an open, unconfirmed mechanism.

## Scope notes, stated plainly

- Every example includes a generated plot and plotting script alongside its
  `results.csv`; each one's own README gives the exact commands to
  regenerate both locally.
- Examples reuse existing, already-regression-tested fixtures wherever one
  existed (root quickstart config, `tests/zns/`, `tests/nvme/`,
  `tests/storage/`, `tests/kv/`, `tests/moe/`) rather than inventing new
  configurations, so each example's correctness is backed by the suite it
  was drawn from, not only this page.
- No raw result XML or hardware data file is committed under `examples/` —
  only small, derived artifacts (`results.csv`, one or two `.png` files, and
  — for two of the four research-inspired examples (11 and 12) — a
  `reference_campaign/` directory holding a fuller historical comparison
  dataset; Examples 13 and 14 do not have one, and need none, since each
  one's own `results.csv` and figure are fully regenerated by that
  example's own scripts rather than checked against an older campaign).
- Nothing under `examples/` claims a hardware measurement. Split-FTL/JBOF
  (Example 08) has a real-enclosure comparison on record as private
  engineering work, not included in this public distribution — see
  `docs/FEATURES.md` §9 for what is and is not claimed about it publicly.
- `make test-examples` checks that each of the 12 core examples above
  actually exercised the mechanism its own README claims (not merely that
  its script exited cleanly); `make test-examples-reference` separately
  checks exact numeric agreement with the committed `results.csv` shown
  here. See [`../docs/EXAMPLE_VERIFICATION.md`](../docs/EXAMPLE_VERIFICATION.md).
