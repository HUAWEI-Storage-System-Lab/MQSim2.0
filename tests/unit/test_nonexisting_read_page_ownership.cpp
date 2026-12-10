// The page allocated for a previously unmapped read is the page that represents it.
//
// N-54, the manager half of the address handoff.  A read whose LPA has no mapping
// is given a real physical page: `AllocateBlockPageForNonexistingUserRead` takes
// the data write frontier of the plane the caller selected, consumes its next page
// index, and books the page into the plane's valid count.
//
// Two things used to go wrong, one at each end of the handoff, and this test pins
// the manager's end.  The caller resolved the read's channel, chip, die and plane
// into a LOCAL COPY, so the manager saw a zero-initialised address and allocated
// every synthetic page in channel 0 / chip 0 / die 0 / plane 0 regardless of where
// the LPA belonged.  The manager then wrote the chosen block and page into a local
// copy of its own, so the page it had just consumed was never handed back.
//
// Measured on the pre-fix tree, two planes and 852 such reads: all 852 allocated
// into plane 0 while the mapping named planes 0 and 1 in a 422/430 split; with
// four topology dimensions in play, 1180 allocations landed in 0.0.0.0 and 1109 of
// them disagreed with the resolved address.  `programTransactionIssued` therefore
// incremented the frontier block while the paired `ProgramTransactionServiced`
// decremented block 0, leaving one block per device at -1563 and ~25 frontier
// blocks never draining -- which made those blocks fail `CanExecuteGcWl` forever
// and so permanently ineligible for garbage collection and wear levelling.
//
// `FlashBlockManagerZNS` has always published its allocation into
// `readTransaction->address`, and `AddressMappingUnitZNS` reads it straight back.
// That pair is the contract; the page-level managers implemented neither half.
//
// WHAT THIS TEST PINS, through both real managers rather than a stand-in: the
// caller-selected topology reaches the manager unchanged, the manager chooses a
// block and page inside that topology, it publishes exactly that address back, the
// frontier advances exactly once, and the program-count reservation is taken on
// the published block and released by the paired call on that same block.  For FDP
// it additionally pins that the published page belongs to the frontier of the
// default reclaim unit handle -- a read carries no FDP placement identity, so
// DEFAULT_RUH_ is what it must use -- and that the block's reclaim identity is
// untouched, because publication moves an address and nothing else.
//
// NOT COVERED HERE: the mapping the address mapping unit then builds from the
// published address.  That is `test_nonexisting_read_mapping_identity.cpp`.
#include <iostream>
#include <string>
#include <vector>

#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerFDP.h"
#include "NVMTransactionFlashRD.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::AllocateBlockPageForNonexistingUserRead "
	"allocated_page_is_published_to_the_transaction";

// Two of every topology dimension, so a test that fixed only the plane while
// silently pinning the channel, chip or die would still fail here.
const unsigned int kChannels = 2, kChips = 2, kDies = 2, kPlanes = 2;
const unsigned int kBlocks = 64, kPages = 64, kStreams = 1;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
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
	return condition;
}

std::string show(const PhysicalPageAddress& a)
{
	return std::to_string(a.ChannelID) + "." + std::to_string(a.ChipID) + "."
		+ std::to_string(a.DieID) + "." + std::to_string(a.PlaneID)
		+ "/blk" + std::to_string(a.BlockID) + "/pg" + std::to_string(a.PageID);
}

bool sameTopology(const PhysicalPageAddress& a, const PhysicalPageAddress& b)
{
	return a.ChannelID == b.ChannelID && a.ChipID == b.ChipID
		&& a.DieID == b.DieID && a.PlaneID == b.PlaneID;
}

// Reads the plane bookkeeping the managers keep protected.  The same shape
// test_static_wl_erase_spread.cpp uses.
template <class Manager>
class Probe : public Manager
{
public:
	using Manager::Manager;
	SSD_Components::PlaneBookKeepingType* Plane(const PhysicalPageAddress& a)
	{
		return &this->plane_manager[a.ChannelID][a.ChipID][a.DieID][a.PlaneID];
	}
	int ProgramCount(const PhysicalPageAddress& a)
	{
		return Plane(a)->Blocks[a.BlockID].Ongoing_user_program_count;
	}
	unsigned int ReclaimGroup(const PhysicalPageAddress& a)
	{
		return Plane(a)->Blocks[a.BlockID].reclaimGroupId;
	}
	unsigned int ReclaimUnit(const PhysicalPageAddress& a)
	{
		return Plane(a)->Blocks[a.BlockID].reclaimUnitId;
	}
};

// A read transaction shaped as the production caller leaves it: the address
// carries the topology resolved from the LPA, and nothing below plane level.
NVMTransactionFlashRD* makeUserRead(stream_id_type stream, LPA_type lpa,
                                    const PhysicalPageAddress& resolved)
{
	return new NVMTransactionFlashRD(Transaction_Source_Type::USERIO, stream,
		/*data_size*/ 4096, lpa, NO_PPA, resolved,
		/*request*/ nullptr, /*content*/ 0, /*related_write*/ nullptr,
		/*read_sectors_bitmap*/ 0, /*timestamp*/ 0);
}

// The whole manager contract, for whichever manager the caller names.
template <class Manager>
void exercise(const std::string& label, Probe<Manager>& bm)
{
	// A plane that is NOT 0.0.0.0, so an allocation that ignores the caller's
	// topology cannot pass by landing where a zero-initialised address points.
	PhysicalPageAddress resolved(1, 1, 1, 1, 0, 0);
	SSD_Components::PlaneBookKeepingType* plane = bm.Plane(resolved);

	// Warm the frontier once.  On a freshly built manager the first frontier page
	// is block 0 page 0, which is exactly what an unset address already holds, so
	// a publication check on the very first allocation could not tell a published
	// address from an untouched one.
	{
		NVMTransactionFlashRD* warm = makeUserRead(0, /*lpa*/ 7, resolved);
		bm.AllocateBlockPageForNonexistingUserRead(warm);
		bm.ProgramTransactionServiced(warm->address);
		delete warm;
	}

	// Snapshot every data frontier of that plane, so the test discovers which one
	// the manager picks rather than being told, and can assert exactly one moved.
	const unsigned int groups = plane->AllocationGroupCount;
	std::vector<unsigned int> block_before(groups), index_before(groups);
	std::vector<int> prog_before(groups);
	for (unsigned int i = 0; i < groups; i++) {
		block_before[i] = plane->Data_wf[i]->BlockID;
		index_before[i] = plane->Data_wf[i]->Current_page_write_index;
		PhysicalPageAddress at(resolved);
		at.BlockID = block_before[i];
		prog_before[i] = bm.ProgramCount(at);
	}

	NVMTransactionFlashRD* tr = makeUserRead(0, /*lpa*/ 1234, resolved);
	const PhysicalPageAddress address_on_entry = tr->address;

	bm.AllocateBlockPageForNonexistingUserRead(tr);

	// 1.  The caller-selected topology reached the manager unchanged.
	check(sameTopology(tr->address, resolved),
		label + ": the page is allocated in the channel/chip/die/plane the caller selected",
		"published " + show(tr->address) + ", caller selected " + show(resolved));

	// 4.  Exactly one frontier of that plane consumed a page.
	unsigned int moved = groups, moved_count = 0;
	for (unsigned int i = 0; i < groups; i++) {
		if (plane->Data_wf[i]->Current_page_write_index != index_before[i]) {
			moved = i;
			++moved_count;
		}
	}
	check(moved_count == 1,
		label + ": exactly one data frontier of that plane consumed a page",
		"frontiers advanced: " + std::to_string(moved_count));
	if (moved == groups) { delete tr; return; }

	PhysicalPageAddress expected(resolved);
	expected.BlockID = block_before[moved];
	expected.PageID = index_before[moved];

	// The transaction must not already have named the page, or publication could
	// pass without the manager doing anything.
	check(!(address_on_entry.BlockID == expected.BlockID
			&& address_on_entry.PageID == expected.PageID),
		label + ": on entry the transaction did NOT already name the page to be allocated",
		"on entry " + show(address_on_entry) + ", allocated " + show(expected));

	// 2 + 3.  The manager chose a block and page in that topology, and published it.
	check(tr->address.BlockID == expected.BlockID && tr->address.PageID == expected.PageID,
		label + ": the manager publishes the block and page it allocated into the transaction",
		"published " + show(tr->address) + ", allocated " + show(expected));

	// 4 (cont).  That frontier advanced by exactly one page.
	check(plane->Data_wf[moved]->Current_page_write_index == index_before[moved] + 1,
		label + ": the frontier advanced by exactly one page",
		"index " + std::to_string(plane->Data_wf[moved]->Current_page_write_index)
			+ ", expected " + std::to_string(index_before[moved] + 1));

	// 7.  The reservation is taken on the PUBLISHED block ...
	check(bm.ProgramCount(tr->address) == prog_before[moved] + 1,
		label + ": the program-count reservation is taken on the published block",
		"count " + std::to_string(bm.ProgramCount(tr->address))
			+ ", expected " + std::to_string(prog_before[moved] + 1));

	// ... and the paired release, made with the transaction's address exactly as
	// the caller makes it, lands on that same block and returns it to zero.
	bm.ProgramTransactionServiced(tr->address);
	check(bm.ProgramCount(tr->address) == prog_before[moved],
		label + ": releasing it with the transaction's address returns that same block "
		"to its prior count, so the pair balances",
		"count " + std::to_string(bm.ProgramCount(tr->address))
			+ ", expected " + std::to_string(prog_before[moved]));

	// 5 + 6 + 8.  Whole-device state after the two allocations above: no page is
	// consumed outside the selected plane, every block's invalid count is within
	// what it has written, and no counter is left negative or outstanding.
	unsigned int consumed_elsewhere = 0, invalid_gt_written = 0, negative = 0, outstanding = 0;
	for (unsigned int ch = 0; ch < kChannels; ch++) {
	 for (unsigned int cp = 0; cp < kChips; cp++) {
	  for (unsigned int d = 0; d < kDies; d++) {
	   for (unsigned int pl = 0; pl < kPlanes; pl++) {
		PhysicalPageAddress at(ch, cp, d, pl, 0, 0);
		SSD_Components::PlaneBookKeepingType* p = bm.Plane(at);
		for (unsigned int b = 0; b < kBlocks; b++) {
			const unsigned int written = p->Blocks[b].Current_page_write_index;
			if (p->Blocks[b].Invalid_page_count > written) { ++invalid_gt_written; }
			const int c = p->Blocks[b].Ongoing_user_program_count;
			if (c < 0) { ++negative; } else if (c > 0) { ++outstanding; }
			if (!sameTopology(at, resolved)) { consumed_elsewhere += written; }
		}
	   }
	  }
	 }
	}
	check(consumed_elsewhere == 0,
		label + ": no page is consumed in any plane other than the one the caller selected "
		"-- no phantom page elsewhere in the device",
		std::to_string(consumed_elsewhere) + " pages consumed outside it");
	check(invalid_gt_written == 0,
		label + ": no block reports more invalid pages than it has written",
		std::to_string(invalid_gt_written) + " blocks do");
	check(negative == 0,
		label + ": no block's outstanding-program count went negative",
		std::to_string(negative) + " blocks did");
	check(outstanding == 0,
		label + ": every outstanding-program count drained back to zero, so no block is "
		"left permanently failing CanExecuteGcWl",
		std::to_string(outstanding) + " blocks still report a program in flight");

	delete tr;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	{
		Probe<SSD_Components::FlashBlockManagerMultiStream> bm(
			/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 1000,
			kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		exercise("MultiStream", bm);
	}

	// FDP: a read carries no placement identity, so the manager places it on the
	// DEFAULT_RUH_ frontier.  Publication must not disturb that.
	{
		Probe<SSD_Components::FlashBlockManagerFDP> bm(
			nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED);
		exercise("FDP", bm);

		PhysicalPageAddress resolved(1, 1, 1, 1, 0, 0);
		NVMTransactionFlashRD* tr = makeUserRead(0, /*lpa*/ 4321, resolved);
		bm.AllocateBlockPageForNonexistingUserRead(tr);

		const unsigned int rg = bm.ReclaimGroup(tr->address);
		const unsigned int ru = bm.ReclaimUnit(tr->address);

		// 9 + 10.  The published page's block carries a real reclaim identity, and
		// the handle is the default one a read with no placement identity must use.
		check(ru != FDPPlacementIdentifierType::INVALID_VALUE
				&& rg != FDPPlacementIdentifierType::INVALID_VALUE,
			"FDP: the published page's block carries a real reclaim identity, not INVALID_VALUE",
			"rg " + std::to_string(rg) + " ru " + std::to_string(ru));
		check(ru == 10,
			"FDP: a synthetic read-miss page belongs to the default reclaim unit handle, "
			"because a read carries no placement identity of its own",
			"ru " + std::to_string(ru) + ", expected DEFAULT_RUH_ = 10");

		bm.ProgramTransactionServiced(tr->address);
		delete tr;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
