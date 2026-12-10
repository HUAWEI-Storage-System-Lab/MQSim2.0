// GCWLStarted must mark the block it was given, and only that block.
//
// N-44.  `GCAndWLUnitBase::runStaticWearleveling` passed a bare
// `flash_block_ID_type` to `GCWLStarted(const PhysicalPageAddress&)`.
// `PhysicalPageAddress`'s constructor has all default parameters and is not
// `explicit`, so the integer converted silently into
// `PhysicalPageAddress(block_id, 0, 0, 0, 0, 0)` -- the block id landing in
// CHANNEL id, the block id itself becoming 0.  The ongoing-GC/WL mark went to
// the wrong block of the wrong plane, the real candidate stayed unmarked, and a
// second erase was created for a block that already had one in flight.
//
// WHAT THIS PINS.  Two things a behavioural test can state exactly:
//
//   1. GCWLStarted(address) marks precisely `address` and leaves every other
//      block alone -- the property the production call site now relies on.
//
//   2. The implicit conversion really does produce a different address.  This
//      is asserted on a LOCAL address value, not by calling the production path
//      with a bare id: the point is to document why the call site must pass an
//      address, without depending on the constructor staying implicit.  Making
//      that constructor `explicit` is a separate repository-wide decision and is
//      deliberately NOT taken here; if it is ever taken, this case becomes a
//      compile error at exactly the line that explains why, which is the right
//      place for it to break.
//
// The block manager is driven directly rather than through a GC unit, because
// these are properties of the bookkeeping primitive itself.
#include <iostream>
#include <string>

#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerBase.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::GCWLStarted marks_the_given_address_only";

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

const unsigned int kChannels = 2;
const unsigned int kChips = 1;
const unsigned int kDies = 1;
const unsigned int kPlanes = 2;
const unsigned int kBlocks = 64;
const unsigned int kPages = 16;

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	SSD_Components::FlashBlockManagerMultiStream bm(
		/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
		/*total_concurrent_streams_no*/ 1,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages);

	// The candidate deliberately sits on a NON-ZERO plane with a NON-ZERO block,
	// so that the wrong-address failure cannot coincide with the right one.
	PhysicalPageAddress candidate(/*channel*/ 0, /*chip*/ 0, /*die*/ 0,
	                              /*plane*/ 1, /*block*/ 7, /*page*/ 0);

	check(!bm.BlockHasOngoingGcWl(candidate),
		"the candidate starts unmarked");

	bm.GCWLStarted(candidate);

	check(bm.BlockHasOngoingGcWl(candidate),
		"GCWLStarted(address) marks the block it was given -- plane 1, block 7");

	// The address the old bare-id call would have produced.  Nothing marked it,
	// so if the production path ever regresses to passing an integer, the
	// candidate above goes unmarked and this one gets marked instead.
	PhysicalPageAddress wrong_from_bare_id = PhysicalPageAddress(7);
	check(wrong_from_bare_id.ChannelID == 7 && wrong_from_bare_id.PlaneID == 0
			&& wrong_from_bare_id.BlockID == 0,
		"converting a bare block id to an address puts it in CHANNEL id and leaves "
		"the block id zero -- this is the silent conversion N-44 rode in on",
		"ch=" + std::to_string(wrong_from_bare_id.ChannelID)
			+ " plane=" + std::to_string(wrong_from_bare_id.PlaneID)
			+ " block=" + std::to_string(wrong_from_bare_id.BlockID));

	// Nothing else may have been touched: neither the block the bare-id
	// conversion names, nor the same block index on the other plane.
	PhysicalPageAddress plane0_block0(0, 0, 0, 0, 0, 0);
	PhysicalPageAddress plane0_block7(0, 0, 0, 0, 7, 0);
	PhysicalPageAddress plane1_block0(0, 0, 0, 1, 0, 0);
	check(!bm.BlockHasOngoingGcWl(plane0_block0),
		"plane 0 block 0 is NOT marked -- that is where the bare-id conversion "
		"used to send the mark");
	check(!bm.BlockHasOngoingGcWl(plane0_block7),
		"the same block index on the other plane is not marked, so the plane "
		"component is honoured");
	check(!bm.BlockHasOngoingGcWl(plane1_block0),
		"a different block on the candidate's own plane is not marked, so the "
		"block component is honoured");

	// And the mark is cleared for exactly that address.
	bm.GCWLFinished(candidate);
	check(!bm.BlockHasOngoingGcWl(candidate),
		"GCWLFinished(address) clears the same block, so the episode is balanced");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
