// Focused linked test: a block's invalid-page bitmap has the extent of its own
// device, not of whichever device was built last.
//
// Every block pool slot carries a bitmap of invalid pages, one bit per page,
// stored as an array of 64-bit words.  Its length is pages-per-block rounded up
// to a word - a property of one device's flash geometry.  It was held in
// `BlockPoolSlotType::Page_vector_size`, a class-static assigned by every block
// manager's constructor from that manager's own `pagesPerBlock`, and read again
// later as the loop bound in `BlockPoolSlotType::Erase()` and in the ZNS block
// allocator.
//
// So the extent an array was allocated with and the extent it was later walked
// with were two different reads of one process-wide variable, and any device
// constructed in between changed the second one.  With two devices of different
// geometry alive at once - which every SplitFTL or JBOF configuration builds a
// loop of, and which this type permits regardless of what the XML parser
// currently allows - that is:
//
//   * large device first, then small: the large device's blocks are walked with
//     the small device's bound, so erasing a block leaves the invalid bits of
//     every page beyond the first 64 set.  A page that was just erased still
//     reads as invalid.  That is what this test detects, with no sanitizer.
//   * small device first, then large: the small device's blocks are walked with
//     the large device's bound, so erasing one writes past the end of its
//     allocation.  Nothing visible changes in the block itself; it is a heap
//     buffer overflow, and AddressSanitizer is what names it.  The asan/ log in
//     this fix's artifacts records it.
//
// Everything here goes through production entry points - InvalidatePage,
// AddErasedBlockToPool, IsPageValid - so it states the defect as observable
// behaviour of the block manager rather than as a property of a variable.

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerBase.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "../sim/Engine.h"

using SSD_Components::BlockPoolSlotType;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::PlaneBookKeepingType;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER BlockPoolSlotType page_vector_extent_is_per_device";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// One plane, a handful of blocks: the smallest geometry in which a block can be
// written, invalidated and erased.  Three blocks of the pool become write
// frontiers for the single stream, so the pool needs more than three.
const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 8, kStreams = 1, kMaxEraseCount = 1000;

// 64 pages is exactly one word of bitmap; 256 pages is four.  A device of each
// size is what makes the shared bound observable.
const unsigned int kSmallPages = 64;
const unsigned int kLargePages = 256;

FlashBlockManagerMultiStream* makeManager(unsigned int pages_per_block)
{
	return new FlashBlockManagerMultiStream(
		/*gc_and_wl_unit*/ nullptr, kMaxEraseCount, kStreams,
		kChannels, kChips, kDies, kPlanes, kBlocks, pages_per_block);
}

PhysicalPageAddress addressOf(unsigned int block, unsigned int page)
{
	PhysicalPageAddress address;
	address.ChannelID = 0; address.ChipID = 0; address.DieID = 0; address.PlaneID = 0;
	address.BlockID = block; address.PageID = page;
	return address;
}

// A block that is not one of the write frontiers, so the test owns it outright.
const unsigned int kBlockUnderTest = kBlocks - 1;

// Marks `pages` of a block as written, so that invalidating them leaves the
// plane's bookkeeping consistent.  The manager's own allocation path would do
// this through a chain of transactions; the counters are what it ends up
// setting, and AddErasedBlockToPool checks them.
void markWritten(FlashBlockManagerMultiStream& manager, unsigned int count)
{
	PlaneBookKeepingType* plane = manager.GetPlaneBookkeepingEntry(addressOf(0, 0));
	plane->Valid_pages_count += count;
	plane->Free_pages_count -= count;
}

// Invalidates one page through the production entry point and reports whether
// the block agrees that it is now invalid.
bool invalidate(FlashBlockManagerMultiStream& manager, unsigned int block, unsigned int page)
{
	PhysicalPageAddress address = addressOf(block, page);
	manager.InvalidatePage(address);
	PlaneBookKeepingType* plane = manager.GetPlaneBookkeepingEntry(address);
	return !manager.IsPageValid(&plane->Blocks[block], page);
}

bool pageIsValid(FlashBlockManagerMultiStream& manager, unsigned int block, unsigned int page)
{
	PlaneBookKeepingType* plane = manager.GetPlaneBookkeepingEntry(addressOf(0, 0));
	return manager.IsPageValid(&plane->Blocks[block], page);
}

// The pages this test invalidates: the first, one in the middle, and the last
// page of the device's own extent - the one an under-sized bound cannot reach.
std::vector<unsigned int> probePages(unsigned int pages_per_block)
{
	std::vector<unsigned int> pages{0, pages_per_block / 2, pages_per_block - 1};
	std::vector<unsigned int> unique;
	for (unsigned int p : pages) {
		bool seen = false;
		for (unsigned int q : unique) if (p == q) seen = true;
		if (!seen) unique.push_back(p);
	}
	return unique;
}

// Invalidate the probe pages, erase the block through AddErasedBlockToPool, and
// require that every one of them reads valid again.  This is the whole contract:
// an erase must reach every word of this block's own bitmap.
void eraseClearsEveryPage(FlashBlockManagerMultiStream& manager, unsigned int pages_per_block,
	const std::string& label)
{
	const std::vector<unsigned int> pages = probePages(pages_per_block);
	markWritten(manager, (unsigned int)pages.size());
	for (unsigned int page : pages) {
		check(invalidate(manager, kBlockUnderTest, page),
		      label + ": page " + std::to_string(page) + " reads invalid after being invalidated");
	}

	PhysicalPageAddress block_address = addressOf(kBlockUnderTest, 0);
	manager.AddErasedBlockToPool(block_address);

	for (unsigned int page : pages) {
		check(pageIsValid(manager, kBlockUnderTest, page),
		      label + ": page " + std::to_string(page) + " of " + std::to_string(pages_per_block)
		      + " reads valid again after the block was erased");
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A. one device alone --------------------------------------------------
	{
		std::unique_ptr<FlashBlockManagerMultiStream> only(makeManager(kSmallPages));
		eraseClearsEveryPage(*only, kSmallPages, "single device");
	}
	{
		std::unique_ptr<FlashBlockManagerMultiStream> only(makeManager(kLargePages));
		eraseClearsEveryPage(*only, kLargePages, "single large device");
	}

	// --- B. two devices, same geometry ---------------------------------------
	{
		std::unique_ptr<FlashBlockManagerMultiStream> a(makeManager(kLargePages));
		std::unique_ptr<FlashBlockManagerMultiStream> b(makeManager(kLargePages));
		eraseClearsEveryPage(*a, kLargePages, "same geometry A");
		eraseClearsEveryPage(*b, kLargePages, "same geometry B");
	}

	// --- C/D. two devices, different geometry, in both construction orders ----
	//
	// Large first: the small device built afterwards used to reduce the bound
	// every block in the process is walked with, so the large device's erase
	// stopped after its first 64 pages.
	{
		std::unique_ptr<FlashBlockManagerMultiStream> large(makeManager(kLargePages));
		std::unique_ptr<FlashBlockManagerMultiStream> small(makeManager(kSmallPages));
		eraseClearsEveryPage(*large, kLargePages, "large-then-small: the large device");
		eraseClearsEveryPage(*small, kSmallPages, "large-then-small: the small device");
	}
	// Small first: the large device built afterwards used to raise the bound, so
	// erasing a block of the small device wrote past the end of its allocation.
	// That is a heap overflow rather than a visible state change; this ordering
	// is here so AddressSanitizer has it to report, and so the small device is
	// checked for correct behaviour either way.
	{
		std::unique_ptr<FlashBlockManagerMultiStream> small(makeManager(kSmallPages));
		std::unique_ptr<FlashBlockManagerMultiStream> large(makeManager(kLargePages));
		eraseClearsEveryPage(*small, kSmallPages, "small-then-large: the small device");
		eraseClearsEveryPage(*large, kLargePages, "small-then-large: the large device");
	}

	// --- E. destruction order -------------------------------------------------
	{
		std::unique_ptr<FlashBlockManagerMultiStream> large(makeManager(kLargePages));
		std::unique_ptr<FlashBlockManagerMultiStream> small(makeManager(kSmallPages));
		small.reset();
		eraseClearsEveryPage(*large, kLargePages, "the large device survives the small one");
	}
	{
		std::unique_ptr<FlashBlockManagerMultiStream> large(makeManager(kLargePages));
		std::unique_ptr<FlashBlockManagerMultiStream> small(makeManager(kSmallPages));
		large.reset();
		eraseClearsEveryPage(*small, kSmallPages, "the small device survives the large one");
	}

	// --- F/G. several devices of mixed geometry, each erased in turn ----------
	//
	// Six live managers is the largest device count tests/nvme builds, here with
	// alternating geometry so that no single bound can serve all of them, and
	// every one of them is erased after all six exist.
	{
		std::vector<std::unique_ptr<FlashBlockManagerMultiStream>> managers;
		std::vector<unsigned int> geometry;
		for (unsigned int i = 0; i < 6; i++) {
			const unsigned int pages = (i % 2 == 0) ? kSmallPages : kLargePages;
			managers.emplace_back(makeManager(pages));
			geometry.push_back(pages);
		}
		for (unsigned int i = 0; i < managers.size(); i++) {
			eraseClearsEveryPage(*managers[i], geometry[i],
			                     "device " + std::to_string(i) + " of six");
		}
	}

	std::cout << "  small_pages_per_block=" << kSmallPages
	          << " large_pages_per_block=" << kLargePages << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
