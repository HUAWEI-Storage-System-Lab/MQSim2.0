# References

Foundational publications, specifications, and research references
behind MQSim 2.0's mechanisms.

## This project

- A. Tavakkol, J. Gómez-Luna, M. Sadrosadati, S. Ghose, O. Mutlu, "MQSim:
  A Framework for Enabling Realistic Studies of Modern Multi-Queue SSD
  Devices," FAST, pp. 49–66, 2018 — the original MQSim framework this
  release is a derivative of. [Read the paper](https://people.inf.ethz.ch/omutlu/pub/MQSim-SSD-simulation-framework_fast18.pdf).
- The MQSim 2.0 HotStorage '26 paper and talk — see `README.md` §9 for
  the full citation, author list, and links to the paper and slides.

## Specifications

- ONFI 5.0 and 6.0 (Open NAND Flash Interface) — the NV-LPDDR4
  Conventional and Smart Command Addressing timing model this release
  implements; see `docs/feature-guides/ONFI_TIMING_MODEL.md` for the
  exact table/section citation behind every constant.
- NVMe Base Specification — Dataset Management (TRIM); see
  `docs/FEATURES.md` §14 for exactly what this release implements of it
  and what it does not.

## Mechanism-specific research background

The design decisions behind several MQSim 1.0 mechanisms that MQSim 2.0
still carries forward — the GC block-selection policies, the
out-of-order transaction scheduler, plane allocation, and the ASCII
trace format — were originally documented inline, next to the
now-removed exhaustive XML parameter descriptions in `README.md`. This
document preserves that supporting literature on its own, since the
parameter prose that anchored it is gone (superseded by
[`CONFIGURATION_REFERENCE.md`](CONFIGURATION_REFERENCE.md)) but the
citations themselves are still useful to a reader who wants the
research background for a specific mechanism.

| # | Reference | Relevant to |
|---|---|---|
| [1] | A. Tavakkol, J. Gómez-Luna, M. Sadrosadati, S. Ghose, O. Mutlu, "MQSim: A Framework for Enabling Realistic Studies of Modern Multi-Queue SSD Devices," FAST, pp. 49–66, 2018. | The original MQSim framework this release is a derivative of — see `README.md` §9 for the full citation. |
| [2] | M. Jung and M. T. Kandemir, "Sprinkler: Maximizing Resource Utilization in Many-chip Solid State Disks," HPCA, pp. 524–535, 2014. | `Transaction_Scheduling_Policy=OUT_OF_ORDER`. |
| [3] | A. Tavakkol et al., "Performance Evaluation of Dynamic Page Allocation Strategies in SSDs," ACM TOMPECS, pp. 7:1–7:33, 2016. | `Plane_Allocation_Scheme` (the 24 channel/chip/die/plane permutations). |
| [4] | B. Van Houdt, "A Mean Field Model for a Class of Garbage Collection Algorithms in Flash-based Solid State Drives," SIGMETRICS, pp. 191–202, 2013. | `GC_Block_Selection_Policy=RANDOM`/`RANDOM_P`/`RANDOM_PP`, and (jointly with [5]) `RGA`. |
| [5] | Y. Li et al., "Stochastic Modeling of Large-Scale Solid-State Storage Systems: Analysis, Design Tradeoffs and Optimization," SIGMETRICS, pp. 179–190, 2013. | `GC_Block_Selection_Policy=RGA`, jointly with [4]. |
| [6] | P. Desnoyers, "Analytic Modeling of SSD Write Performance," SYSTOR, pp. 12:1–12:10, 2012. | `GC_Block_Selection_Policy=FIFO`. |
| [7] | J. Lee et al., "Preemptible I/O Scheduling of Garbage Collection for Solid State Drives," Vol. 32, No. 2, pp. 247–260, 2013. | `Preemptible_GC_Enabled`, `GC_Hard_Threshold`. |
| [8] | J. S. Bucy et al., "The DiskSim Simulation Environment Version 4.0 Reference Manual," CMU Tech Rep. CMU-PDL-08-101, 2008. | The ASCII trace format `IO_Flow_Parameter_Set_Trace_Based` reads — see `CONFIGURATION_REFERENCE.md`'s Trace-based workload table. |

See [`docs/FEATURES.md`](FEATURES.md) §13 for the current, qualified
status of each GC block-selection policy, and
[`CONFIGURATION_REFERENCE.md`](CONFIGURATION_REFERENCE.md) for every
parameter named above.
