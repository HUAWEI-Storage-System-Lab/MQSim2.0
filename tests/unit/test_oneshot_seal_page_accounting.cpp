// Sealing a partly written one-shot wordline must invalidate the pages it
// abandons in the BLOCK as well as in the plane.
//
// Q-07.  A one-shot wordline can only be programmed as a whole, so when a write
// lands in a wordline that is never filled, `SealOneShotWordline` advances
// `Current_page_write_index` to the next wordline boundary and gives up on the
// pages in between.  That much is correct and is deliberately unchanged here.
// What it used to do with those abandoned pages was adjust the PLANE's
// `Free_pages_count` and `Invalid_pages_count` and nothing else.  The block that
// owns them kept `Invalid_page_count` where it was and left their bits clear in
// `Invalid_page_bitmap`, so:
//
//   * `IsPageValid` went on reporting them VALID even though they sit below the
//     write index and can never be programmed.  Once the block had no program
//     outstanding, garbage collection could pick it, and the mapping barrier
//     read the page's metadata -- still NO_LPA, because nothing ever programmed
//     it -- and indexed `GlobalMappingTable` with it.  That array is a raw
//     `new[]`, so this was undefined behaviour reached BEFORE the diagnostic
//     that reported it.
//
//   * `AddErasedBlockToPool` returns `block->Invalid_page_count` to the plane's
//     free count when the block is erased.  That counter was short by exactly
//     the abandoned pages, so every erase of such a block leaked them out of the
//     free pool permanently.
//
// WHAT THIS PINS.  The complete FREE -> INVALID transition, on both managers
// that implement sealing and on all three write frontiers each of them seals:
// the block's bitmap and counter move with the plane's, the watermark still
// advances to the boundary, the abandoned pages cannot be handed out again, the
// pages already programmed in the bundle stay valid, the one-shot statistic
// still counts them, and the plane's invalid total agrees with the sum over its
// blocks.  That last agreement is computed here by summing the blocks, not by
// reading the running total the fix added to the plane record, so this test can
// also be built against a source tree from before the fix -- where it fails.
//
// The managers are driven through their own allocation entry points rather than
// by writing bookkeeping fields directly, so a regression anywhere between the
// allocation path and the seal is visible here.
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
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::SealOneShotWordline "
	"abandoned_pages_are_invalidated_in_the_block";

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
const unsigned int kBundle = 4;      // QLC: four pages share a wordline.
const unsigned int kWritten = 1;     // One page programmed, three abandoned.

// Summed here rather than read from the plane's running total, so that this test
// compiles and runs against a source tree from before that total existed -- which
// is what makes it a differential test of the fix rather than of its bookkeeping.
unsigned int blockInvalidSum(PlaneBookKeepingType* pbk)
{
	unsigned int total = 0;
	for (unsigned int b = 0; b < kBlocks; b++) {
		total += pbk->Blocks[b].Invalid_page_count;
	}
	return total;
}

NVMTransactionFlashWR* makeWrite(Transaction_Source_Type source, uint16_t handle)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	NVMTransactionFlashWR* tr = new NVMTransactionFlashWR(source, /*stream*/ 0, /*bytes*/ 4096,
		/*lpa*/ 0, /*ppa*/ 0, at, /*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, handle),
		/*content*/ 0, /*related_read*/ nullptr, /*sectors*/ 0xFF, /*timestamp*/ 0);
	// Set deliberately rather than relying on the constructor argument above: this
	// overload of NVMTransactionFlashWR takes fdpPlacementIdentifier and never
	// stores it, unlike the two overloads that do assign it. That is a separate
	// defect, reported on its own; pinning it here would make this test fail for a
	// reason that has nothing to do with one-shot sealing.
	tr->fdpPlacementIdentifier = FDPPlacementIdentifierType(0, handle);
	return tr;
}

// One scenario: write `kWritten` pages onto one frontier, then seal the wordline
// they landed in and check everything the seal is responsible for.
void runScenario(SSD_Components::FlashBlockManagerBase& bm, const std::string& label,
	Transaction_Source_Type source, uint16_t handle, bool mapping_frontier)
{
	PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);

	// The GC write frontier is chosen from the VICTIM block's reclaim unit handle,
	// while the seal picks its frontier from the transaction's own handle, so the
	// two only agree when the victim was written under that same handle. That is
	// the ordinary case under PERSISTENTLY_ISOLATED, which is what this stands in
	// for; give the stand-in victim the handle under test so the seal and the
	// allocation address the same frontier.
	pbk->Blocks[1].reclaimGroupId = 0;
	pbk->Blocks[1].reclaimUnitId = handle;

	const unsigned int free_before = pbk->Free_pages_count;
	const unsigned int invalid_before = pbk->Invalid_pages_count;
	const unsigned int block_sum_before = blockInvalidSum(pbk);
	const unsigned int oneshot_before = pbk->InvalidatedPagesOneShotProgramming;

	NVMTransactionFlashWR* last = nullptr;
	for (unsigned int i = 0; i < kWritten; i++) {
		last = makeWrite(source, handle);
		if (mapping_frontier) {
			bm.AllocateBlockPageForAddrTranslationWrite(last, /*is_for_gc*/ false);
		} else if (source == Transaction_Source_Type::GC_WL) {
			PhysicalPageAddress old(0, 0, 0, 0, 1, 0);
			bm.AllocateBlockPageForGcWrite(last, old);
		} else {
			bm.AllocateBlockPageUserWrite(last);
		}
	}

	const flash_block_ID_type block_id = last->address.BlockID;
	BlockPoolSlotType* block = &pbk->Blocks[block_id];
	const unsigned int index_after_writes = block->Current_page_write_index;
	const unsigned int block_invalid_before = block->Invalid_page_count;

	check(index_after_writes == kWritten,
		label + ": the wordline is only partly written before the seal",
		"write index " + std::to_string(index_after_writes));

	bm.SealOneShotWordline(last, kBundle);

	const unsigned int abandoned = kBundle - kWritten;

	// 5. The watermark advances to the next legal one-shot boundary, unchanged.
	check(block->Current_page_write_index == kBundle,
		label + ": the write index advances to the wordline boundary",
		"write index " + std::to_string(block->Current_page_write_index));

	// 1. Every abandoned page is invalid in the block's own bitmap.
	bool all_abandoned_invalid = true;
	for (unsigned int p = kWritten; p < kBundle; p++) {
		if (bm.IsPageValid(block, p)) {
			all_abandoned_invalid = false;
		}
	}
	check(all_abandoned_invalid,
		label + ": every abandoned page is marked invalid in the block's bitmap");

	// 8. The page that really was programmed is untouched.
	bool written_still_valid = true;
	for (unsigned int p = 0; p < kWritten; p++) {
		if (!bm.IsPageValid(block, p)) {
			written_still_valid = false;
		}
	}
	check(written_still_valid,
		label + ": the pages already programmed in the bundle stay valid");

	// 2. The block's own counter moves by the abandoned count.
	check(block->Invalid_page_count == block_invalid_before + abandoned,
		label + ": the block's invalid page count rises by the abandoned count",
		std::to_string(block_invalid_before) + " -> " + std::to_string(block->Invalid_page_count));

	// 3./4. The plane moves by the same amount, FREE -> INVALID.
	check(pbk->Invalid_pages_count == invalid_before + abandoned,
		label + ": the plane's invalid page count rises by the abandoned count",
		std::to_string(invalid_before) + " -> " + std::to_string(pbk->Invalid_pages_count));
	check(pbk->Free_pages_count == free_before - kWritten - abandoned,
		label + ": the plane's free page count falls by the written and abandoned pages",
		std::to_string(free_before) + " -> " + std::to_string(pbk->Free_pages_count));

	// 7. The one-shot statistic still counts them, and counts them once.
	check(pbk->InvalidatedPagesOneShotProgramming == oneshot_before + abandoned,
		label + ": the one-shot invalidation statistic rises by the abandoned count",
		std::to_string(oneshot_before) + " -> "
			+ std::to_string(pbk->InvalidatedPagesOneShotProgramming));

	// 9./10. No double accounting, and the block and plane totals agree -- the
	// invariant checkBookkeepingCorrectness enforces in production.
	check(blockInvalidSum(pbk) == block_sum_before + abandoned,
		label + ": the summed block invalid count rises by the abandoned count exactly once",
		std::to_string(block_sum_before) + " -> " + std::to_string(blockInvalidSum(pbk)));
	check(pbk->Invalid_pages_count == blockInvalidSum(pbk),
		label + ": the plane's invalid count agrees with the sum over its blocks",
		std::to_string(pbk->Invalid_pages_count) + " vs " + std::to_string(blockInvalidSum(pbk)));

	// 6. An abandoned page can never be handed out again: allocation resumes at
	// the boundary, so the next write cannot land inside the sealed wordline.
	NVMTransactionFlashWR* next = makeWrite(source, handle);
	if (mapping_frontier) {
		bm.AllocateBlockPageForAddrTranslationWrite(next, /*is_for_gc*/ false);
	} else if (source == Transaction_Source_Type::GC_WL) {
		PhysicalPageAddress old(0, 0, 0, 0, 1, 0);
		bm.AllocateBlockPageForGcWrite(next, old);
	} else {
		bm.AllocateBlockPageUserWrite(next);
	}
	check(!(next->address.BlockID == block_id && next->address.PageID < kBundle),
		label + ": the next allocation cannot reuse a page of the sealed wordline",
		"block " + std::to_string(next->address.BlockID) + " page "
			+ std::to_string(next->address.PageID));
	delete next;

	for (unsigned int p = kWritten; p < kBundle; p++) {
		if (bm.IsPageValid(block, p)) {
			check(false, label + ": abandoned page stayed valid after reallocation check");
			break;
		}
	}
	delete last;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// MultiStream: the conventional, non-FDP block manager.
	{
		SSD_Components::FlashBlockManagerMultiStream bm(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			/*total_concurrent_streams_no*/ 1,
			kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		runScenario(bm, "MultiStream USERIO", Transaction_Source_Type::USERIO, 0, false);
	}
	{
		SSD_Components::FlashBlockManagerMultiStream bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		runScenario(bm, "MultiStream GC_WL", Transaction_Source_Type::GC_WL, 0, false);
	}
	{
		SSD_Components::FlashBlockManagerMultiStream bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		runScenario(bm, "MultiStream MAPPING", Transaction_Source_Type::MAPPING, 0, true);
	}

	// FDP: the same three frontiers, reached through a placement handle.
	{
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);
		runScenario(bm, "FDP USERIO", Transaction_Source_Type::USERIO, 1, false);
	}
	{
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);
		runScenario(bm, "FDP GC_WL", Transaction_Source_Type::GC_WL, 1, false);
	}
	{
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);
		runScenario(bm, "FDP MAPPING", Transaction_Source_Type::MAPPING, 1, true);
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
