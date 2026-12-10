// The one-shot seal must act on the frontier the GC allocator actually used.
//
// N-57.  Under `INITIALLY_ISOLATED`, `AllocateBlockPageForGcWrite` sends every
// garbage-collection relocation into ONE shared frontier,
// `GC_wf[managementId(stream, DEFAULT_RGI_, DEFAULT_RUH_)]`, and stamps its
// replacement blocks `{DEFAULT_RGI_, DEFAULT_RUH_}`.  That co-location is the
// mode's contract -- the enum says so in one line: "Isolation only on first
// write; GC may co-locate data later" -- and this test asserts it rather than
// treating it as the defect.
//
// A garbage-collection transaction carries its VICTIM's handle, which for an
// explicit host page is 0..9.  `SealOneShotWordline` computed its frontier index
// from that handle for every source, so under this mode it addressed
// `GC_wf[0..9]` -- frontiers the write had never been in.  Its block-identity
// test could not match, it returned having done nothing, and the abandoned part
// of the partial one-shot wordline was never retired: the write index was not
// advanced past the wordline and the skipped pages were not invalidated.  Later
// garbage-collection allocations then handed out those very pages.
//
// THE BASIS IS THIS SIMULATOR'S OWN CONTRACT, not a claim about hardware.
// `SealOneShotWordline` exists to retire the remainder of a wordline on which a
// partial one-shot program has been issued; Q-07 is the stage that established
// what happens when that retirement is skipped.  Under `INITIALLY_ISOLATED` the
// mechanism was simply never reached for explicit handles, so the pages it was
// written to retire stayed available.
//
// WHAT THIS TEST IS CAREFUL NOT TO ASSERT.  It does NOT require the destination
// block's handle to equal the transaction's handle.  Under `INITIALLY_ISOLATED`
// they deliberately differ -- the block is `DEFAULT_RUH_` while the transaction
// keeps the victim's handle for mapping and attribution (N-52, N-54) -- and
// encoding equality would write the PERSISTENTLY_ISOLATED contract into the
// wrong mode.  The invariant under test is narrower and is the one that was
// broken: the seal selects the same physical frontier the allocator selected.
//
// DIFFERENTIAL.  Cases A (handle 1) and B (handle 2) fail against the pre-N-57
// source root -- the seal returns early, the write index does not advance, the
// abandoned pages stay valid, and the next allocation lands inside the sealed
// wordline.  Case C (handle 10) passes on both trees: a victim already carrying
// the internal handle names the shared frontier by accident, which is exactly
// why it is here as the control.  The PERSISTENTLY_ISOLATED case passes on both
// trees, pinning that this repair leaves that mode and N-52 untouched.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FlashBlockManagerFDP.h"
#include "FlashBlockManagerBase.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::BlockPoolSlotType;
using SSD_Components::DeviceStats;
using SSD_Components::FlashBlockManagerBase;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::RUHIsolationModes;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::SealOneShotWordline "
	"seal_addresses_the_frontier_the_gc_allocator_used";

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 64;
const unsigned int kBundle = 4;        // QLC: four pages to a wordline.

// Mirrors FlashBlockManagerFDP::DEFAULT_RUH_, which is private.  Handles
// 0..MAXPIDS_ are host-nameable; the last one is the internal default.
const uint16_t kDefaultRuh = FDPPlacementIdentifierType::HANDLE_COUNT - 1;
const uint16_t kDefaultRgi = 0;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	std::cout << (condition ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!condition) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return condition;
}

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

// A seal branch calls into the GC unit when it takes a replacement frontier, so
// one has to exist.  It is asked nothing this test depends on.
class StubGcUnit : public SSD_Components::GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm)
		: GCAndWLUnitBase("n57.gc", nullptr, bm, nullptr, nullptr,
			SSD_Components::GC_Block_Selection_Policy_Type::GREEDY,
			0.05, false, 0.01, kChannels, kChips, kDies, kPlanes, kBlocks, kPages, 8,
			false, 0.0, 1, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

// A relocation write carrying the victim's handle, which is what garbage
// collection rebinds into it when the read completes.
NVMTransactionFlashWR* makeGcWrite(uint16_t victim_handle)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	NVMTransactionFlashWR* tr = new NVMTransactionFlashWR(
		Transaction_Source_Type::GC_WL, 0, 4096, 0, 0, at, nullptr,
		FDPPlacementIdentifierType(kDefaultRgi, victim_handle), 0, nullptr, 0xFF, 0);
	return tr;
}

// Allocates one relocation page through the manager's own entry point, from a
// victim block posed with `victim_handle`.
NVMTransactionFlashWR* allocateGcPage(FlashBlockManagerFDP& bm, PlaneBookKeepingType* pbk,
	uint16_t victim_handle, flash_block_ID_type victim_block)
{
	pbk->Blocks[victim_block].reclaimGroupId = kDefaultRgi;
	pbk->Blocks[victim_block].reclaimUnitId = victim_handle;
	NVMTransactionFlashWR* tr = makeGcWrite(victim_handle);
	PhysicalPageAddress old(0, 0, 0, 0, victim_block, 0);
	bm.AllocateBlockPageForGcWrite(tr, old);
	return tr;
}

// Which GC_wf slot currently holds `block`.  With one stream, managementId is the
// handle itself, so the slot index IS the frontier's handle.
bool findGcSlot(PlaneBookKeepingType* pbk, flash_block_ID_type block, unsigned int& slot)
{
	for (unsigned int g = 0; g < pbk->AllocationGroupCount; g++) {
		if (pbk->GC_wf[g] != nullptr && pbk->GC_wf[g]->BlockID == block) { slot = g; return true; }
	}
	return false;
}

// One victim population, driven all the way through allocation, sealing and the
// next allocation.  `expected_slot` is the frontier the allocator must have used.
void runCase(RUHIsolationModes mode, const std::string& label,
	uint16_t victim_handle, uint16_t expected_slot, bool expect_block_is_default)
{
	FlashBlockManagerFDP bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, mode);
	StubGcUnit gc(&bm);
	bm.SetGCAndWLUnit(&gc);

	PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);

	// ---- 1 to 3.  The allocator's placement policy, asserted as the contract. ----
	NVMTransactionFlashWR* first = allocateGcPage(bm, pbk, victim_handle, 1);
	unsigned int slot = 0;
	if (!check(findGcSlot(pbk, first->address.BlockID, slot),
		label + ": the relocation lands on a GC frontier")) { delete first; return; }

	check(first->fdpPlacementIdentifier.placementHandle == victim_handle,
		label + ": the transaction keeps the victim's handle -- provenance is not rewritten",
		"handle " + std::to_string(first->fdpPlacementIdentifier.placementHandle));
	check(slot == expected_slot,
		label + ": the allocator used the frontier its mode prescribes",
		"slot " + std::to_string(slot) + ", expected " + std::to_string(expected_slot));

	BlockPoolSlotType* frontier = pbk->GC_wf[slot];
	const uint16_t block_handle = frontier->reclaimUnitId;
	if (expect_block_is_default) {
		check(block_handle == kDefaultRuh && frontier->reclaimGroupId == kDefaultRgi,
			label + ": the destination block carries the shared internal identity, which is "
			"what INITIALLY_ISOLATED means -- not the transaction's handle",
			"block {" + std::to_string(frontier->reclaimGroupId) + ","
				+ std::to_string(block_handle) + "}");
	} else {
		check(block_handle == victim_handle,
			label + ": the destination block carries the victim's handle, as "
			"PERSISTENTLY_ISOLATED requires",
			"block handle " + std::to_string(block_handle));
	}
	delete first;

	// ---- 4.  Put the frontier one page into a fresh wordline. -------------------
	// A wordline boundary minus nothing: start the wordline, then allocate ONE page
	// of it, so pages 1..kBundle-1 of that wordline are the abandoned remainder.
	const unsigned int wordline_start = kBundle * 4;
	frontier->Current_page_write_index = wordline_start;

	NVMTransactionFlashWR* partial = allocateGcPage(bm, pbk, victim_handle, 1);
	check(partial->address.PageID == wordline_start,
		label + ": the partial bundle's page is the first of its wordline",
		"page " + std::to_string(partial->address.PageID));

	const unsigned int boundary = wordline_start + kBundle;

	// ---- 5 and 6.  The real seal, and whether it acted at all. ------------------
	bm.SealOneShotWordline(partial, kBundle);

	check(frontier->Current_page_write_index == boundary,
		label + ": the seal acted on this frontier and advanced the write index to the "
		"wordline boundary",
		"write index " + std::to_string(frontier->Current_page_write_index)
			+ ", expected " + std::to_string(boundary));

	// ---- 8.  Every abandoned page of that wordline is retired. ------------------
	bool all_retired = true;
	std::string still_valid;
	for (unsigned int p = wordline_start + 1; p < boundary; p++) {
		if (bm.IsPageValid(frontier, p)) {
			all_retired = false;
			still_valid += " " + std::to_string(p);
		}
	}
	check(all_retired,
		label + ": every abandoned page of the partial wordline is invalidated",
		still_valid.empty() ? "" : "still valid:" + still_valid);

	// ---- 9 and 10.  The next relocation cannot land inside the sealed wordline. --
	NVMTransactionFlashWR* next = allocateGcPage(bm, pbk, victim_handle, 1);
	check(next->address.BlockID != frontier->BlockID || next->address.PageID >= boundary,
		label + ": the next relocation is allocated at or beyond the sealed boundary, so "
		"no page the seal retired is handed out again",
		"page " + std::to_string(next->address.PageID) + ", boundary "
			+ std::to_string(boundary));
	delete next;
	delete partial;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// A and B: explicit host handles, the population the defect bit.
	runCase(RUHIsolationModes::INITIALLY_ISOLATED, "A INITIALLY_ISOLATED, explicit handle 1",
		/*victim*/ 1, /*expected slot*/ kDefaultRuh, /*block is default*/ true);
	runCase(RUHIsolationModes::INITIALLY_ISOLATED, "B INITIALLY_ISOLATED, explicit handle 2",
		/*victim*/ 2, /*expected slot*/ kDefaultRuh, /*block is default*/ true);

	// C: a victim already carrying the internal handle -- the control that passes
	// on both trees, because its handle names the shared frontier by coincidence.
	runCase(RUHIsolationModes::INITIALLY_ISOLATED,
		"C INITIALLY_ISOLATED, internal handle 10 (control)",
		/*victim*/ kDefaultRuh, /*expected slot*/ kDefaultRuh, /*block is default*/ true);

	// The other mode: per-victim frontier, unchanged by N-57.
	runCase(RUHIsolationModes::PERSISTENTLY_ISOLATED,
		"D PERSISTENTLY_ISOLATED, explicit handle 1 (control)",
		/*victim*/ 1, /*expected slot*/ 1, /*block is default*/ false);
	runCase(RUHIsolationModes::PERSISTENTLY_ISOLATED,
		"E PERSISTENTLY_ISOLATED, explicit handle 2 (control)",
		/*victim*/ 2, /*expected slot*/ 2, /*block is default*/ false);

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
