// M2.2 Checkpoint 1.  SSD_Components::PslcCapacity's capacity/feasibility
// arithmetic, verified against hand-derived values -- a test that recomputed
// the formula under test would pass against any formula, including a wrong
// one, so every expectation below is computed independently here, not by
// calling the production function with different arguments.
//
// WHAT THIS PINS.
//   A. Reservation rounding is CEILING, not half-up (corrected in the second
//      M2.1 verification round -- see docs/pslc/M2.1_VERIFICATION_REPORT.md's
//      "SECOND CORRECTNESS-CLOSURE ROUND", Issue 1). Half-up would round
//      64*10% = 6.4 down to 6; ceiling rounds it up to 7, matching the task's
//      own "upward block reservation rounding" instruction.
//   B. The approved QLC-4:1 and TLC-3:1 effective-capacity relationships
//      (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md Sec 1.3/Sec 2.2).
//   C. The task's own 1024-block/plane worked example, reproduced exactly:
//      bare headroom +72, +41, +10, -5, +80 for 0/10/20/25% pSLC at 7% OP and
//      20% at 15% OP (see the verification report's Issue 1 section).
//   D. reservationPercent == 0 reproduces the PRE-PSLC physical/logical page
//      counts exactly -- the "disabled is byte-identical" guarantee, proved
//      here at the arithmetic level rather than assumed.
//   E. No integer overflow at a large (but plausible) geometry.
#include <cstdint>
#include <iostream>
#include <string>

#include "../../src/ssd/PslcCapacityModel.h"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER PslcCapacity::ComputeEffectiveCapacity reservation_rounds_up_not_half_up";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { if (!detail.empty()) std::cout << "          " << detail << std::endl; ++failures; }
}

std::string u64(uint64_t v) { return std::to_string(v); }

}  // namespace

using namespace SSD_Components::PslcCapacity;

int main()
{
	std::cout << kTrigger << std::endl;

	// ---- A. Bits per cell matches FlashTypes.h's enum values exactly. ------
	check(BitsPerCell(Flash_Technology_Type::SLC) == 1, "A: SLC = 1 bit/cell");
	check(BitsPerCell(Flash_Technology_Type::MLC) == 2, "A: MLC = 2 bits/cell");
	check(BitsPerCell(Flash_Technology_Type::TLC) == 3, "A: TLC = 3 bits/cell");
	check(BitsPerCell(Flash_Technology_Type::QLC) == 4, "A: QLC = 4 bits/cell");

	// ---- B. Reservation rounding: CEILING, not half-up. ---------------------
	// 64 * 10% = 6.4 -> half-up would give 6; ceiling must give 7.
	check(ReservedBlocksPerPlane(64, 10) == 7,
		"B: 64 blocks * 10% rounds UP to 7 (half-up would wrongly give 6)",
		"got " + u64(ReservedBlocksPerPlane(64, 10)));
	// An exact multiple has nothing to round: 1024 * 25% = 256 exactly.
	check(ReservedBlocksPerPlane(1024, 25) == 256, "B: exact percentage is unchanged by rounding");
	// The smallest possible nonzero reservation: any percent > 0 on any
	// nonzero block count must reserve AT LEAST 1 block -- never silently 0.
	check(ReservedBlocksPerPlane(1024, 1) == 11,
		"B: 1024 * 1% = 10.24 rounds up to 11, never down to 10");
	check(ReservedBlocksPerPlane(100, 0) == 0, "B: 0% reservation is exactly 0 (the disabled case)");

	// ---- C. The task's own 1024-block/plane, single-plane worked example. --
	// One plane, so per-plane figures equal device-wide figures directly.
	{
		struct Case { unsigned int pct; double op; int64_t expectedBareHeadroom; };
		const Case cases[] = {
			{ 0, 0.07, 72 },
			{ 10, 0.07, 41 },
			{ 20, 0.07, 10 },
			{ 25, 0.07, -5 },
			{ 20, 0.15, 80 },
		};
		for (const Case& c : cases) {
			const EffectiveCapacity cap = ComputeEffectiveCapacity(
				1024, 1024, /*planeCount=*/1, c.pct, Flash_Technology_Type::QLC, c.op);
			const int64_t bareHeadroom =
				(int64_t)cap.nativeBlocksPerPlane - (int64_t)(cap.hostVisibleLogicalPages / 1024);
			check(bareHeadroom == c.expectedBareHeadroom,
				"C: pct=" + u64(c.pct) + " op=" + std::to_string(c.op) + " bare headroom matches the task's reference value",
				"expected " + std::to_string(c.expectedBareHeadroom) + ", got " + std::to_string(bareHeadroom));
		}
	}

	// ---- C2. The same five configurations through the real feasibility
	// check, with the project's own GC admission cap (10) and the
	// recommended default fold-back reserve (2) -- confirming 0% and the
	// 15%-OP case are feasible, and 10/20/25% at 7% OP are correctly
	// rejected once the real operational reserve is included (see the
	// verification report's Issue 1 "further, previously-undisclosed
	// finding"). ----------------------------------------------------------
	{
		struct Case { unsigned int pct; double op; bool expectedFeasible; };
		const Case cases[] = {
			{ 0, 0.07, true },
			{ 10, 0.07, false },
			{ 20, 0.07, false },
			{ 25, 0.07, false },
			{ 20, 0.15, true },
		};
		for (const Case& c : cases) {
			const EffectiveCapacity cap = ComputeEffectiveCapacity(
				1024, 1024, /*planeCount=*/1, c.pct, Flash_Technology_Type::QLC, c.op);
			const FeasibilityResult feas = CheckFeasibility(
				cap.nativeBlocksPerPlane, /*pageNoPerBlock=*/1024, cap.hostVisibleLogicalPages,
				/*planeCount=*/1, /*gcExecThreshold=*/0.05, /*maxOngoingGcReqsPerPlane=*/10,
				/*foldbackReserveBlocksPerPlane=*/2);
			check(feas.feasible == c.expectedFeasible,
				"C2: pct=" + u64(c.pct) + " op=" + std::to_string(c.op) + " feasibility matches expectation",
				"available=" + u64(feas.availableNativeDataBlocksPerPlane) + " needed=" + u64(feas.hostVisibleBlocksPerPlane));
		}
	}

	// ---- D. reservationPercent == 0 reproduces the pre-pSLC formula
	// exactly: effective capacity equals plain physical capacity, and
	// host-visible equals the existing AddressMappingUnitBase.cpp formula
	// (floor(physical * (1 - OP))). -----------------------------------------
	{
		const unsigned int blockNoPerPlane = 512, pageNoPerBlock = 256, planeCount = 8;
		const double op = 0.07;
		const EffectiveCapacity cap = ComputeEffectiveCapacity(
			blockNoPerPlane, pageNoPerBlock, planeCount, /*reservationPercent=*/0, Flash_Technology_Type::QLC, op);
		const uint64_t physicalPages = (uint64_t)blockNoPerPlane * pageNoPerBlock * planeCount;
		const uint64_t expectedHostVisible = (uint64_t)((double)physicalPages * (1.0 - op));
		check(cap.reservedBlocksPerPlane == 0, "D: disabled reserves exactly 0 blocks");
		check(cap.nativeBlocksPerPlane == blockNoPerPlane, "D: disabled -- native blocks equal the full device");
		check(cap.effectiveTotalPhysicalCapacityPages == physicalPages,
			"D: disabled -- effective capacity equals plain physical capacity",
			"expected " + u64(physicalPages) + ", got " + u64(cap.effectiveTotalPhysicalCapacityPages));
		check(cap.hostVisibleLogicalPages == expectedHostVisible,
			"D: disabled -- host-visible capacity matches the existing (unmodified) overprovisioning formula exactly",
			"expected " + u64(expectedHostVisible) + ", got " + u64(cap.hostVisibleLogicalPages));
	}

	// ---- B2. QLC 4:1 and TLC 3:1 effective-capacity relationships. ---------
	{
		// A single fully-reserved plane (100% -- not a legal XML value, but a
		// valid arithmetic input) isolates the per-block ratio directly:
		// effective capacity must be exactly physical/bits_per_cell.
		const EffectiveCapacity qlc = ComputeEffectiveCapacity(16, 256, 1, 100, Flash_Technology_Type::QLC, 0.0);
		check(qlc.effectiveTotalPhysicalCapacityPages == (16ull * 256ull) / 4ull,
			"B2: QLC pSLC block contributes exactly 1/4 of its physical page count",
			"got " + u64(qlc.effectiveTotalPhysicalCapacityPages));
		const EffectiveCapacity tlc = ComputeEffectiveCapacity(16, 258, 1, 100, Flash_Technology_Type::TLC, 0.0);
		check(tlc.effectiveTotalPhysicalCapacityPages == (16ull * 258ull) / 3ull,
			"B2: TLC pSLC block contributes exactly 1/3 of its physical page count",
			"got " + u64(tlc.effectiveTotalPhysicalCapacityPages));
	}

	// ---- E. No overflow at a large, plausible real-device geometry. -------
	// 64 channels * 8 chips * 4 dies * 4 planes * 8192 blocks * 2048 pages =
	// about 2^45 physical pages -- comfortably inside uint64_t, but well past
	// where a naive 32-bit intermediate product would silently wrap.
	{
		const uint32_t blockNoPerPlane = 8192, pageNoPerBlock = 2048, planeCount = 64u * 8u * 4u * 4u;
		const EffectiveCapacity cap = ComputeEffectiveCapacity(
			blockNoPerPlane, pageNoPerBlock, planeCount, 10, Flash_Technology_Type::QLC, 0.07);
		const long double expectedPhysical = (long double)blockNoPerPlane * pageNoPerBlock * planeCount;
		check(cap.effectiveTotalPhysicalCapacityPages > 0 &&
			(long double)cap.effectiveTotalPhysicalCapacityPages < expectedPhysical,
			"E: large-geometry effective capacity is positive, below raw physical capacity, and does not wrap",
			"got " + u64(cap.effectiveTotalPhysicalCapacityPages));
		check(cap.hostVisibleLogicalPages < cap.effectiveTotalPhysicalCapacityPages,
			"E: large-geometry host-visible capacity is strictly below effective capacity (OP > 0)");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
