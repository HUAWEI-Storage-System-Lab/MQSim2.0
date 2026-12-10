// M2.2 Checkpoint 1 closure, Task 3.  FlashBlockManagerFDP/MultiStream/ZNS
// must each carry the DEVICE'S OWN configured Flash_Technology through to
// FlashBlockManagerBase, not an accidental QLC default -- the limitation the
// previous checkpoint report flagged and this round's commit fixes.
//
// WHAT THIS PINS.  IsBlockFullyWritten's PSLC-mode branch divides
// pagesPerBlock by BitsPerCell(flash_technology_). Constructing the SAME
// block manager class with TLC vs. QLC and feeding IsBlockFullyWritten a
// PSLC-mode block at the SAME Current_page_write_index must therefore give
// DIFFERENT answers (TLC: pagesPerBlock/3; QLC: pagesPerBlock/4) -- if the
// constructor silently defaulted to QLC regardless of what was passed, the
// TLC case would wrongly behave like QLC and this test would catch it
// directly, not by inference from the capacity model alone.
//
// The block manager is driven directly, with no Engine and no GC unit,
// following test_gc_wl_erase_bookkeeping.cpp's own established pattern for
// this exact class.
#include <iostream>
#include <string>

#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerFDP.h"
#include "FlashBlockManagerBase.h"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::IsBlockFullyWritten technology_is_the_devices_own_not_a_qlc_default";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { if (!detail.empty()) std::cout << "          " << detail << std::endl; ++failures; }
}

const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1, kBlocks = 8;
// 24 physical pages/block: divisible by both 3 (TLC) and 4 (QLC), so both
// cases land on an exact, unambiguous effective page count.
const unsigned int kPages = 24;

SSD_Components::BlockPoolSlotType MakePslcBlock(unsigned int write_index)
{
	SSD_Components::BlockPoolSlotType block{};
	block.Mode = BlockDensityMode::PSLC;
	block.Current_page_write_index = write_index;
	return block;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- FlashBlockManagerMultiStream: TLC vs QLC. -------------------------
	{
		SSD_Components::FlashBlockManagerMultiStream tlc_bm(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			Flash_Technology_Type::TLC);
		SSD_Components::FlashBlockManagerMultiStream qlc_bm(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			Flash_Technology_Type::QLC);

		SSD_Components::BlockPoolSlotType tlc_full = MakePslcBlock(kPages / 3);   // 8
		SSD_Components::BlockPoolSlotType qlc_full = MakePslcBlock(kPages / 4);   // 6

		check(tlc_bm.IsBlockFullyWritten(&tlc_full),
			"MultiStream(TLC): a PSLC-mode block is full at pagesPerBlock/3 (=8), not /4",
			"got full=" + std::string(tlc_bm.IsBlockFullyWritten(&tlc_full) ? "true" : "false"));
		check(!tlc_bm.IsBlockFullyWritten(&qlc_full),
			"MultiStream(TLC): a block written to pagesPerBlock/4 (=6) is NOT yet full under TLC's own 1/3 ratio");

		check(qlc_bm.IsBlockFullyWritten(&qlc_full),
			"MultiStream(QLC): a PSLC-mode block is full at pagesPerBlock/4 (=6), not /3",
			"got full=" + std::string(qlc_bm.IsBlockFullyWritten(&qlc_full) ? "true" : "false"));
		check(!qlc_bm.IsBlockFullyWritten(&tlc_full),
			"MultiStream(QLC): a block written to pagesPerBlock/3 (=8) overshoots QLC's own 1/4 ratio (6) and so was already full earlier -- not equal to this index");

		// Disabled-pSLC / native-mode behavior is completely unaffected by which
		// technology was passed: the comparison is always against the full,
		// unconditional pagesPerBlock for a NATIVE-mode block, for both.
		SSD_Components::BlockPoolSlotType native_full{};
		native_full.Mode = BlockDensityMode::NATIVE;
		native_full.Current_page_write_index = kPages;
		check(tlc_bm.IsBlockFullyWritten(&native_full) && qlc_bm.IsBlockFullyWritten(&native_full),
			"NATIVE-mode blocks are full at the full device pagesPerBlock (24) under either technology, unchanged");
	}

	// ---- FlashBlockManagerFDP: the same proof, for the class D1.10 names as
	// the first real pSLC integration point. FDP's own initial write-frontier
	// setup (one per management-id slot) needs more free blocks than the
	// MultiStream case above -- 64 blocks/plane, matching the geometry
	// test_fdp_initial_isolation_seal.cpp's own existing FDP unit test
	// already uses, rather than kBlocks (8), which starves FDP's own
	// construction-time frontier allocation with "Requesting a free block
	// from an empty pool!" -- a fixture-sizing requirement of FDP's real,
	// unmodified initializeBookkeepingData(), not anything this round changed.
	{
		const unsigned int kFdpBlocks = 64, kFdpPages = 24;
		SSD_Components::FlashBlockManagerFDP tlc_fdp(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1, kChannels, kChips, kDies, kPlanes, kFdpBlocks, kFdpPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED, Flash_Technology_Type::TLC);
		SSD_Components::FlashBlockManagerFDP qlc_fdp(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1, kChannels, kChips, kDies, kPlanes, kFdpBlocks, kFdpPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED, Flash_Technology_Type::QLC);

		SSD_Components::BlockPoolSlotType tlc_full = MakePslcBlock(kPages / 3);
		SSD_Components::BlockPoolSlotType qlc_full = MakePslcBlock(kPages / 4);

		check(tlc_fdp.IsBlockFullyWritten(&tlc_full),
			"FDP(TLC): a PSLC-mode block is full at pagesPerBlock/3 (=8)");
		check(qlc_fdp.IsBlockFullyWritten(&qlc_full),
			"FDP(QLC): a PSLC-mode block is full at pagesPerBlock/4 (=6)");
		check(!tlc_fdp.IsBlockFullyWritten(&qlc_full),
			"FDP(TLC) does not mistake QLC's own full-index (6) for its own (8)");
		check(!qlc_fdp.IsBlockFullyWritten(&tlc_full),
			"FDP(QLC) does not mistake TLC's own full-index (8) for its own (6)");
	}

	// ---- The accidental-default regression this directly guards against:
	// if FlashBlockManagerFDP/MultiStream's own constructors silently dropped
	// the technology argument (reverting to this checkpoint's QLC default
	// regardless of what the caller passed), the TLC cases above would
	// behave identically to the QLC cases -- which the checks already above
	// would have caught (tlc_bm.IsBlockFullyWritten(&tlc_full) would be
	// false, since a default-QLC block manager expects 6, not 8). No
	// additional assertion is needed beyond what already ran; this comment
	// records the failure mode the test exists to catch.

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
