// Pages abandoned by a one-shot seal must come back to the free pool when the
// block is erased -- exactly once, and with no drift over repeated cycles.
//
// Q-07, second consequence.  `AddErasedBlockToPool` gives the plane back exactly
// `block->Invalid_page_count` free pages and takes the same number off its
// invalid count.  While sealing recorded its abandoned pages only in the plane,
// that block counter was short by the abandoned count, so each erase of such a
// block returned fewer free pages than the block actually held.  The plane's own
// consistency check could not see it: `Total = Free + Valid + Invalid` still
// balanced, because the pages stayed counted as invalid forever.  They simply
// stopped being usable, once per seal, permanently, until the plane eventually
// tripped "ran out of free pages".
//
// WHAT THIS PINS.  A full seal-to-erase cycle returns the plane to precisely the
// state it started in, and repeating the cycle does not accumulate a deficit.
// The free page count is the assertion that matters: it is the quantity that was
// leaking, and it is visible to a tree from before the fix, so this test fails
// there rather than failing to compile.
//
// The write frontier is stepped off the block by hand rather than by filling it,
// because filling a frontier makes the manager call into the GC unit, and these
// managers are deliberately built here without one.
#include <iostream>
#include <string>

#include "FlashBlockManagerFDP.h"
#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerBase.h"
#include "NVMTransactionFlashWR.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::BlockPoolSlotType;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::AddErasedBlockToPool "
	"one_shot_abandoned_pages_return_to_the_free_pool";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
}

const unsigned int kChannels = 1;
const unsigned int kChips = 1;
const unsigned int kDies = 1;
const unsigned int kPlanes = 1;
const unsigned int kBlocks = 64;
const unsigned int kPages = 64;
const unsigned int kBundle = 4;
const unsigned int kCycles = 5;

NVMTransactionFlashWR* makeWrite(uint16_t handle)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	NVMTransactionFlashWR* tr = new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, /*stream*/ 0, /*bytes*/ 4096, /*lpa*/ 0, /*ppa*/ 0,
		at, /*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, handle),
		/*content*/ 0, /*related_read*/ nullptr, /*sectors*/ 0xFF, /*timestamp*/ 0);
	// This constructor overload drops the placement identifier it is handed; that
	// is a separate defect, reported on its own. Set it so this test measures
	// erase conservation and nothing else.
	tr->fdpPlacementIdentifier = FDPPlacementIdentifierType(0, handle);
	return tr;
}

void runCycles(SSD_Components::FlashBlockManagerBase& bm, const std::string& label, uint16_t handle)
{
	PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);

	const unsigned int free_at_start = pbk->Free_pages_count;
	const unsigned int invalid_at_start = pbk->Invalid_pages_count;
	const unsigned int valid_at_start = pbk->Valid_pages_count;
	const unsigned int pool_at_start = bm.GetPoolSize(plane);

	for (unsigned int cycle = 0; cycle < kCycles; cycle++) {
		// One page written into a fresh wordline, so the seal abandons the rest.
		NVMTransactionFlashWR* tr = makeWrite(handle);
		bm.AllocateBlockPageUserWrite(tr);
		const flash_block_ID_type block_id = tr->address.BlockID;
		BlockPoolSlotType* block = &pbk->Blocks[block_id];

		bm.SealOneShotWordline(tr, kBundle);

		// The one written page is superseded, as an overwrite would supersede it.
		PhysicalPageAddress written(0, 0, 0, 0, block_id, 0);
		bm.InvalidatePage(written);

		check(block->Invalid_page_count == kBundle,
			label + ": before the erase the block owns all " + std::to_string(kBundle)
				+ " pages of the sealed wordline as invalid",
			"cycle " + std::to_string(cycle) + ", block invalid "
				+ std::to_string(block->Invalid_page_count));

		// Step the frontier off this block so it can be erased, without filling it.
		if (pbk->Data_wf != nullptr) {
			for (unsigned int g = 0; g < pbk->AllocationGroupCount; g++) {
				if (pbk->Data_wf[g] == block) {
					pbk->Data_wf[g] = pbk->getAFreeBlock(false);
					pbk->Data_wf[g]->Stream_id = 0;
					pbk->Data_wf[g]->reclaimGroupId = 0;
					pbk->Data_wf[g]->reclaimUnitId = handle;
				}
			}
		}

		const unsigned int erase_count_before = block->Erase_count;
		PhysicalPageAddress block_address(0, 0, 0, 0, block_id, 0);
		bm.AddErasedBlockToPool(block_address);

		check(block->Erase_count == erase_count_before + 1,
			label + ": the block records the erase", "cycle " + std::to_string(cycle));
		check(block->Invalid_page_count == 0,
			label + ": the erased block's invalid page count resets",
			"cycle " + std::to_string(cycle) + ", got "
				+ std::to_string(block->Invalid_page_count));
		check(block->Current_page_write_index == 0,
			label + ": the erased block's write index resets", "cycle " + std::to_string(cycle));

		bool all_valid_again = true;
		for (unsigned int p = 0; p < kBundle; p++) {
			if (!bm.IsPageValid(block, p)) {
				all_valid_again = false;
			}
		}
		check(all_valid_again,
			label + ": the erased block's pages are all valid again",
			"cycle " + std::to_string(cycle));

		// The whole point: nothing was lost on the way round.
		check(pbk->Free_pages_count == free_at_start,
			label + ": the plane's free page count returns to its starting value -- the "
				"abandoned pages were not leaked",
			"cycle " + std::to_string(cycle) + ", " + std::to_string(free_at_start)
				+ " -> " + std::to_string(pbk->Free_pages_count));
		check(pbk->Invalid_pages_count == invalid_at_start,
			label + ": the plane's invalid page count returns to its starting value",
			"cycle " + std::to_string(cycle) + ", " + std::to_string(invalid_at_start)
				+ " -> " + std::to_string(pbk->Invalid_pages_count));
		check(pbk->Valid_pages_count == valid_at_start,
			label + ": the plane's valid page count returns to its starting value",
			"cycle " + std::to_string(cycle) + ", " + std::to_string(valid_at_start)
				+ " -> " + std::to_string(pbk->Valid_pages_count));

		delete tr;
	}

	// No cumulative drift after repeated cycles, which is what a per-cycle leak
	// would have produced.
	check(pbk->Free_pages_count == free_at_start,
		label + ": after " + std::to_string(kCycles)
			+ " seal-and-erase cycles the free page count has not drifted",
		std::to_string(free_at_start) + " -> " + std::to_string(pbk->Free_pages_count));
	check(bm.GetPoolSize(plane) == pool_at_start,
		label + ": the free block pool is the size it started at",
		std::to_string(pool_at_start) + " -> " + std::to_string(bm.GetPoolSize(plane)));
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	{
		SSD_Components::FlashBlockManagerMultiStream bm(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1,
			kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		runCycles(bm, "MultiStream", 0);
	}
	{
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);
		runCycles(bm, "FDP", 1);
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
