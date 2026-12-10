#ifndef PSLC_CAPACITY_MODEL_H
#define PSLC_CAPACITY_MODEL_H

#include <cstdint>
#include "../nvm_chip/FlashMemory/FlashTypes.h"

/* M2.2 Checkpoint 1.  Pure, stateless pSLC capacity/feasibility arithmetic,
 * implementing docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §1 exactly (the
 * corrected equations from the second verification round -- see
 * docs/pslc/M2.1_VERIFICATION_REPORT.md's "SECOND CORRECTNESS-CLOSURE
 * ROUND"). Deliberately header-only and dependent on nothing but FlashTypes.h
 * so it is unit-testable with no Engine, no simulated clock, and no other
 * production translation unit linked -- the same style already used by
 * test_sca_channel_arbiter.
 *
 * Two related but distinct computations live here, and they must not be
 * conflated:
 *   1. ComputeEffectiveCapacity -- PRECISE, page-level. Feeds the device's
 *      real, reported host-visible capacity (wired into
 *      AddressMappingUnitBase's total_logical_pages_no derivation). Must
 *      reproduce the EXISTING, unmodified overprovisioning formula exactly
 *      when pSLC is disabled (reservationPercent == 0).
 *   2. CheckFeasibility -- a configuration-time yes/no gate. Converts the
 *      same precise host-visible-pages figure to a per-plane block count via
 *      CEILING division (never under-estimate how many native blocks are
 *      needed) before comparing against available native blocks. This
 *      conversion is intentionally separate from (1)'s own arithmetic so the
 *      two can never silently diverge: CheckFeasibility takes (1)'s own
 *      output as an input, it does not recompute it differently. */
namespace SSD_Components
{
	namespace PslcCapacity
	{
		// bits_per_cell(SLC)=1, (MLC)=2, (TLC)=3, (QLC)=4 -- FlashTypes.h's own
		// Flash_Technology_Type values are already 1..4 in this exact order, but
		// this function names the relationship explicitly rather than relying on
		// the enum's numeric values matching bits-per-cell by coincidence.
		inline unsigned int BitsPerCell(Flash_Technology_Type technology)
		{
			switch (technology) {
				case Flash_Technology_Type::SLC: return 1;
				case Flash_Technology_Type::MLC: return 2;
				case Flash_Technology_Type::TLC: return 3;
				case Flash_Technology_Type::QLC: return 4;
			}
			return 1;
		}

		/* M2.3 Checkpoint 2.  Physical page-ID stride for a PSLC-mode block
		 * (docs/pslc/M2.1_VERIFICATION_REPORT.md Sec 2.2a's guardrail,
		 * implemented here rather than assumed): a PSLC-mode block programs
		 * only the first (LSB) bit-plane of each wordline, so its Nth
		 * LOGICAL write lands at PHYSICAL page ID N*bits_per_cell (0, 4, 8,
		 * ... for QLC), never N directly. A NATIVE-mode block's logical and
		 * physical page IDs remain identical (stride 1) -- this function
		 * reproduces that unconditionally for NATIVE, so it is safe to call
		 * unconditionally rather than only inside a PSLC-specific branch.
		 *
		 * This is a PURE ADDRESSING FUNCTION, not a routing decision: it
		 * answers "what physical page does logical write N correspond to on
		 * THIS block", given the block's own mode and the device's own
		 * technology. It deliberately does not touch, and is not wired into,
		 * the existing host-write/GC-write allocation functions
		 * (AllocateBlockPageUserWrite and friends) -- doing so would be
		 * foreground pSLC routing, which this checkpoint (and the one before
		 * it) explicitly excludes. Controlled tests call this directly to
		 * construct correctly-addressed transactions against a block they
		 * have explicitly marked PSLC themselves. */
		inline flash_page_ID_type PhysicalPageIdForLogicalWrite(
			flash_page_ID_type logical_write_index, BlockDensityMode mode, Flash_Technology_Type technology)
		{
			if (mode == BlockDensityMode::PSLC) {
				return logical_write_index * (flash_page_ID_type)BitsPerCell(technology);
			}
			return logical_write_index;
		}

		/* Reservation rounding (D3 + the second verification round's Issue 1
		 * correction): CEILING, not half-up. Computed in 64-bit so
		 * blockNoPerPlane * reservationPercent cannot overflow a 32-bit
		 * intermediate even at the largest geometries this project's own test
		 * fixtures use (and well beyond). reservationPercent == 0 is the
		 * pSLC-disabled case and must return exactly 0 -- callers should not
		 * need a separate branch for it, but it is cheap to guarantee here too. */
		inline uint32_t ReservedBlocksPerPlane(uint32_t blockNoPerPlane, uint32_t reservationPercent)
		{
			if (reservationPercent == 0) {
				return 0;
			}
			const uint64_t numerator = (uint64_t)blockNoPerPlane * (uint64_t)reservationPercent;
			return (uint32_t)((numerator + 99ULL) / 100ULL);
		}

		struct EffectiveCapacity
		{
			uint32_t reservedBlocksPerPlane = 0;
			uint32_t nativeBlocksPerPlane = 0;
			// Device-wide, pSLC-aware physical page count -- the ONLY new input
			// into the existing, unmodified overprovisioning formula (§1.4).
			// Physical address-space accounting (total_physical_pages_no,
			// ppaToAddress/addressToPpa) is NEVER derived from this value --
			// see §2.2a's guardrail; this struct is a capacity/host-visibility
			// computation only.
			uint64_t effectiveTotalPhysicalCapacityPages = 0;
			// = floor(effectiveTotalPhysicalCapacityPages * (1 - OP)), device-wide.
			uint64_t hostVisibleLogicalPages = 0;
		};

		/* §1.2-§1.4 of the implementation contract. When reservationPercent == 0
		 * this reproduces AddressMappingUnitBase.cpp's existing formula exactly:
		 * reservedBlocksPerPlane == 0, so effectiveTotalPhysicalCapacityPages ==
		 * the device's plain physical page count, and hostVisibleLogicalPages ==
		 * the existing total_logical_pages_no. This is the byte-identical-when-
		 * disabled guarantee (test #1 of the checkpoint's test contract), proved
		 * by construction here rather than by a separate code path. */
		inline EffectiveCapacity ComputeEffectiveCapacity(
			uint32_t blockNoPerPlane,
			uint32_t pageNoPerBlock,
			uint32_t planeCount,
			uint32_t reservationPercent,
			Flash_Technology_Type technology,
			double overprovisioningRatio)
		{
			EffectiveCapacity r;
			r.reservedBlocksPerPlane = ReservedBlocksPerPlane(blockNoPerPlane, reservationPercent);
			r.nativeBlocksPerPlane = blockNoPerPlane - r.reservedBlocksPerPlane;
			const unsigned int bits = BitsPerCell(technology);

			const uint64_t nativePhysicalPagesPerPlane = (uint64_t)r.nativeBlocksPerPlane * (uint64_t)pageNoPerBlock;
			// A pSLC-mode block's EFFECTIVE logical capacity is 1/bits of its
			// physical page count (§1.3) -- real-valued in general (e.g. a QLC
			// block contributes exactly pageNoPerBlock/4 effective pages), kept
			// as a double here deliberately: this matches the precision the
			// EXISTING overprovisioning formula already uses for its own (1-OP)
			// multiplication (AddressMappingUnitBase.cpp:52), so pSLC does not
			// introduce a new rounding convention alongside the established one.
			const double pslcEffectivePagesPerPlane =
				(double)r.reservedBlocksPerPlane * (double)pageNoPerBlock / (double)bits;
			const double effectivePerPlane = (double)nativePhysicalPagesPerPlane + pslcEffectivePagesPerPlane;
			const double effectiveTotal = effectivePerPlane * (double)planeCount;

			// Exact: nativePhysicalPagesPerPlane and planeCount are both
			// integer-valued, and pslcEffectivePagesPerPlane's own fractional
			// part (if any) is resolved by the single floor() immediately below,
			// not lost silently here.
			r.effectiveTotalPhysicalCapacityPages = (uint64_t)effectiveTotal;
			r.hostVisibleLogicalPages = (uint64_t)(effectiveTotal * (1.0 - overprovisioningRatio));
			return r;
		}

		/* §1.6: GCThreshold reuses GCAndWLUnitBase's existing
		 * block_pool_gc_threshold formula (GCAndWLUnitBase.cpp:57-67) exactly --
		 * confirmed, by this project's own existing preconditioning math
		 * (FTL.cpp's "the garbage-collection reserve is divided out because
		 * those blocks are not available to hold data") and its existing
		 * precondition-feasibility check (AddressMappingUnitPageLevel.cpp's
		 * blocks_spoken_for = free_blocks_reserved_for_gc + 1), to already be
		 * this codebase's own convention for "blocks unavailable for data" at
		 * configuration/capacity-planning time -- not a misapplication of a
		 * runtime-only trigger watermark (CheckGcRequired's own, separate use
		 * of the same number). Applied to nativeBlocksPerPlane specifically
		 * (the native sub-pool's own post-reservation size), per the scoping
		 * decision in M2.1_IMPLEMENTATION_CONTRACT.md §1.6. */
		inline uint32_t GCThreshold(uint32_t nativeBlocksPerPlane, double gcExecThreshold, uint32_t maxOngoingGcReqsPerPlane)
		{
			uint32_t threshold = (uint32_t)(gcExecThreshold * (double)nativeBlocksPerPlane);
			if (threshold < 1) {
				threshold = 1;
			}
			if (threshold < maxOngoingGcReqsPerPlane) {
				threshold = maxOngoingGcReqsPerPlane;
			}
			return threshold;
		}

		struct FeasibilityResult
		{
			uint32_t gcThresholdBlocks = 0;
			uint32_t requiredNativeHeadroomBlocks = 0; // gcThreshold + 1 (write frontier) + foldback reserve
			uint64_t hostVisibleBlocksPerPlane = 0;    // ceil(hostVisibleLogicalPages/planeCount / pageNoPerBlock)
			uint64_t availableNativeDataBlocksPerPlane = 0;
			bool feasible = false;
		};

		/* §1.5/§1.6: the corrected invariant -- NativeBlocksPerPlane minus
		 * operational headroom must cover the FULL host-visible capacity,
		 * never netted against pSLC's own capacity (pSLC is pure transit, never
		 * a second, independently-reclaimable pool -- see the implementation
		 * contract's §1.5 for the full derivation of why the superseded
		 * "Np >= H - S" form was wrong).
		 *
		 * hostVisibleLogicalPagesDeviceWide and planeCount are taken as given
		 * (the SAME values ComputeEffectiveCapacity produced) rather than
		 * recomputed here, so the feasibility check and the real host-visible
		 * capacity can never silently diverge from each other. */
		inline FeasibilityResult CheckFeasibility(
			uint32_t nativeBlocksPerPlane,
			uint32_t pageNoPerBlock,
			uint64_t hostVisibleLogicalPagesDeviceWide,
			uint32_t planeCount,
			double gcExecThreshold,
			uint32_t maxOngoingGcReqsPerPlane,
			uint32_t foldbackReserveBlocksPerPlane)
		{
			FeasibilityResult r;
			r.gcThresholdBlocks = GCThreshold(nativeBlocksPerPlane, gcExecThreshold, maxOngoingGcReqsPerPlane);
			r.requiredNativeHeadroomBlocks = r.gcThresholdBlocks + 1u + foldbackReserveBlocksPerPlane;

			const uint64_t hostVisiblePagesPerPlane = hostVisibleLogicalPagesDeviceWide / (uint64_t)planeCount;
			// Ceiling: a fractional remainder still needs a whole extra block --
			// never round the REQUIREMENT down, only ever round it up.
			r.hostVisibleBlocksPerPlane = (hostVisiblePagesPerPlane + (uint64_t)pageNoPerBlock - 1ULL) / (uint64_t)pageNoPerBlock;

			r.availableNativeDataBlocksPerPlane = (nativeBlocksPerPlane > r.requiredNativeHeadroomBlocks)
				? (uint64_t)(nativeBlocksPerPlane - r.requiredNativeHeadroomBlocks)
				: 0ULL;
			r.feasible = r.availableNativeDataBlocksPerPlane >= r.hostVisibleBlocksPerPlane;
			return r;
		}
	}
}

#endif // !PSLC_CAPACITY_MODEL_H
