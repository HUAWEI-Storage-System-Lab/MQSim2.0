// A write frontier replaced by a one-shot seal must keep the block type it had.
//
// N-51.  `getAFreeBlock(bool for_mapping_data)` stamps `Holds_mapping_data` on
// the block it hands back.  Every ordinary allocation path passes the right
// value -- data and GC frontiers `false`, translation frontiers `true` -- but
// `SealOneShotWordline` passed `true` in all three of its branches, in both
// managers that implement sealing.  The copy-paste origin is still visible in
// the source: the comment "the current write frontier block for translation
// pages is written to the end" sat above the DATA branch.
//
// So when a seal filled a data or GC frontier exactly to `pagesPerBlock`, its
// replacement block was marked as holding mapping data and then filled with
// user data.  When garbage collection later selected that block,
// `SetBarrierForAccessingPhysicalBlock` took its `Holds_mapping_data` branch,
// read a data LPA out of a page's metadata, and used it to index
// `GlobalTranslationDirectory` -- an array with one entry per translation page,
// hundreds of times smaller than the LPA space.  Measured on the fixture that
// exposed this: the directory had 3 entries and the index used was 636.  The
// out-of-bounds read happened before the diagnostic that reported it, and
// without that diagnostic the relocation would have gone on to WRITE the same
// out-of-bounds entry.
//
// WHAT THIS PINS.  The block type of the replacement block, for all three
// frontiers of both managers -- six branches, each exercised directly rather
// than inferred from its sibling -- together with the rest of what replacement
// is supposed to do: the sealed block is left full, the frontier now points at a
// different block that starts empty, and exactly one block leaves the free pool.
//
// N-52 extends this with the other half of what a replacement frontier owes:
// its FDP reclaim identity.  getAFreeBlock hands back a block whose
// reclaimGroupId and reclaimUnitId are the INVALID_VALUE that Erase() restores,
// and every path that takes a frontier is expected to stamp the real identity on
// it.  Two seal branches did not -- GC_wf and Translation_wf -- so a frontier
// could stay at 0xFFFF, and garbage collection reads a victim block's identity
// back out to place the relocated copy, feeding 0xFFFF to managementId, which
// indexes the per-handle frontier arrays (eleven entries per stream) with it.
//
// Identity is an FDP concept: FlashBlockManagerMultiStream never reads or writes
// these fields, so only the FDP cases below assert them.
//
// DIFFERENTIAL.  Against a source tree from before the fix, the Data_wf and
// GC_wf cases fail in both managers -- the replacement comes back marked as a
// translation block -- while the Translation_wf cases pass on both trees,
// because those branches were always correct.  For identity the split is
// different: the FDP GC_wf and Translation_wf assertions fail pre-fix and the
// Data_wf ones pass, because that branch already set identity.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FlashBlockManagerFDP.h"
#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerBase.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::BlockPoolSlotType;
using SSD_Components::DeviceStats;
using SSD_Components::FlashBlockManagerBase;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::Transaction_Source_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::SealOneShotWordline "
	"replacement_frontier_keeps_its_block_type";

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

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 64;
const unsigned int kBundle = 4;   // QLC: four pages to a wordline.

std::vector<std::unique_ptr<DeviceStats>> stats_pool;

DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

// Two seal branches call into the GC unit when they take a new frontier, so one
// has to exist.  It is asked nothing this test depends on.
class StubGcUnit : public SSD_Components::GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm)
		: GCAndWLUnitBase("n51.gc", /*amu*/ nullptr, bm, /*tsu*/ nullptr, /*phy*/ nullptr,
			SSD_Components::GC_Block_Selection_Policy_Type::GREEDY,
			/*gc_threshold*/ 0.05, /*preemptible*/ false, /*hard_threshold*/ 0.01,
			kChannels, kChips, kDies, kPlanes, kBlocks, kPages, /*sectors*/ 8,
			/*copyback*/ false, /*rho*/ 0.0, /*max_ongoing*/ 1,
			/*dynamic_wl*/ false, /*static_wl*/ false, /*static_wl_threshold*/ 100,
			/*seed*/ 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

enum Frontier { DATA, GC, TRANSLATION };

NVMTransactionFlashWR* makeWrite(Transaction_Source_Type source, uint16_t handle)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	NVMTransactionFlashWR* tr = new NVMTransactionFlashWR(source, /*stream*/ 0, /*bytes*/ 4096,
		/*lpa*/ 0, /*ppa*/ 0, at, /*user_io_request*/ nullptr,
		FDPPlacementIdentifierType(0, handle), /*content*/ 0, /*related_read*/ nullptr,
		/*sectors*/ 0xFF, /*timestamp*/ 0);
	// This constructor overload drops the placement identifier it is handed; a
	// separate reported defect. Set it so this test measures block type only.
	tr->fdpPlacementIdentifier = FDPPlacementIdentifierType(0, handle);
	return tr;
}

// Allocate one page on the chosen frontier, through the manager's own entry point.
NVMTransactionFlashWR* allocateOne(FlashBlockManagerBase& bm, Frontier f, uint16_t handle)
{
	if (f == TRANSLATION) {
		NVMTransactionFlashWR* tr = makeWrite(Transaction_Source_Type::MAPPING, handle);
		bm.AllocateBlockPageForAddrTranslationWrite(tr, /*is_for_gc*/ false);
		return tr;
	}
	if (f == GC) {
		NVMTransactionFlashWR* tr = makeWrite(Transaction_Source_Type::GC_WL, handle);
		PhysicalPageAddress old(0, 0, 0, 0, 1, 0);
		bm.AllocateBlockPageForGcWrite(tr, old);
		return tr;
	}
	NVMTransactionFlashWR* tr = makeWrite(Transaction_Source_Type::USERIO, handle);
	bm.AllocateBlockPageUserWrite(tr);
	return tr;
}

BlockPoolSlotType** frontierArray(PlaneBookKeepingType* pbk, Frontier f)
{
	return f == DATA ? pbk->Data_wf : (f == GC ? pbk->GC_wf : pbk->Translation_wf);
}

// Fill the chosen frontier to one page inside its last wordline, then seal it so
// the seal -- not ordinary allocation -- is what takes the replacement block.
void runScenario(FlashBlockManagerBase& bm, const std::string& label, Frontier f,
	uint16_t handle, bool expect_mapping_block, bool check_fdp_identity)
{
	PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);

	// The GC frontier is chosen from the victim block's handle, so give the
	// stand-in victim the handle under test.
	pbk->Blocks[1].reclaimGroupId = 0;
	pbk->Blocks[1].reclaimUnitId = handle;

	NVMTransactionFlashWR* tr = allocateOne(bm, f, handle);
	const flash_block_ID_type sealed_id = tr->address.BlockID;

	// Find which frontier slot this block is on, without reaching for the
	// manager's private management-id arithmetic.
	BlockPoolSlotType** wf = frontierArray(pbk, f);
	unsigned int slot = 0;
	bool found = false;
	for (unsigned int g = 0; g < pbk->AllocationGroupCount; g++) {
		if (wf[g] != nullptr && wf[g]->BlockID == sealed_id) { slot = g; found = true; break; }
	}
	if (!check(found, label + ": the allocated page is on a write frontier of its own kind")) {
		delete tr;
		return;
	}
	BlockPoolSlotType* sealed = wf[slot];

	// Step to one page inside the final wordline, so the seal completes the block.
	sealed->Current_page_write_index = kPages - kBundle + 1;
	delete tr;
	tr = allocateOne(bm, f, handle);

	const unsigned int pool_before = bm.GetPoolSize(plane);
	bm.SealOneShotWordline(tr, kBundle);
	BlockPoolSlotType* replacement = wf[slot];

	check(sealed->Current_page_write_index == kPages,
		label + ": the sealed block is left written to the end",
		"write index " + std::to_string(sealed->Current_page_write_index));
	check(replacement != sealed,
		label + ": the seal takes a replacement block for the frontier");
	if (replacement != sealed) {
		check(replacement->Holds_mapping_data == expect_mapping_block,
			label + ": the replacement block's type matches the frontier -- "
				+ std::string(expect_mapping_block ? "mapping" : "data"),
			std::string("Holds_mapping_data = ") + (replacement->Holds_mapping_data ? "true" : "false")
				+ ", expected " + (expect_mapping_block ? "true" : "false"));
		check(replacement->Current_page_write_index == 0,
			label + ": the replacement block starts empty");
		check(replacement->Stream_id == 0,
			label + ": the replacement block carries the stream it was taken for");
		check(bm.GetPoolSize(plane) == pool_before - 1,
			label + ": exactly one block leaves the free pool",
			std::to_string(pool_before) + " -> " + std::to_string(bm.GetPoolSize(plane)));
		check(pbk->Invalid_pages_count == pbk->Invalid_pages_count_in_blocks,
			label + ": the Q-07 block/plane invalid-page invariant still holds",
			std::to_string(pbk->Invalid_pages_count) + " vs "
				+ std::to_string(pbk->Invalid_pages_count_in_blocks));
		if (check_fdp_identity) {
			// NRG_ is 1, so the only legal reclaim group is 0, which is also
			// DEFAULT_RGI_ -- the value the ordinary GC path assigns and the value a
			// host write may carry. The handle is the one under test for every
			// frontier kind: the ordinary GC path takes it from the victim block,
			// which is where garbage collection got the transaction's own handle.
			check(replacement->reclaimGroupId != FDPPlacementIdentifierType::INVALID_VALUE
				&& replacement->reclaimUnitId != FDPPlacementIdentifierType::INVALID_VALUE,
				label + ": the replacement frontier is not left without an FDP identity",
				"rgi = " + std::to_string(replacement->reclaimGroupId)
					+ ", ruh = " + std::to_string(replacement->reclaimUnitId));
			check(replacement->reclaimGroupId == 0,
				label + ": the replacement frontier's reclaim group is the only legal one",
				"rgi = " + std::to_string(replacement->reclaimGroupId));
			check(replacement->reclaimUnitId == handle,
				label + ": the replacement frontier carries the handle it serves",
				"ruh = " + std::to_string(replacement->reclaimUnitId)
					+ ", expected " + std::to_string(handle));
		}
	}
	delete tr;
}


// INITIALLY_ISOLATED picks the GC frontier with the internal default handle.  The
// seal used to address it by the transaction's own handle instead, so its
// block-identity test never matched and it returned having done nothing; that was
// pinned here as deferred, and N-57 has since repaired it -- the seal now
// addresses the frontier the allocator used, so it acts and takes the replacement
// like every other frontier.  What this case still guards is unchanged: N-52
// giving the replacement an identity must not change WHICH frontier the seal acts
// on, which is why the slot is located by block and re-checked afterwards.  The
// mode's own contract -- one shared GC frontier carrying DEFAULT_RUH_ -- is
// asserted in tests/unit/test_fdp_initial_isolation_seal.cpp.
void runInitiallyIsolatedNonReplacement()
{
	SSD_Components::FlashBlockManagerFDP bm(
		nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED);
	StubGcUnit gc(&bm);
	bm.SetGCAndWLUnit(&gc);

	PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);
	pbk->Blocks[1].reclaimGroupId = 0;
	pbk->Blocks[1].reclaimUnitId = 1;

	NVMTransactionFlashWR* tr = allocateOne(bm, GC, 1);
	const flash_block_ID_type sealed_id = tr->address.BlockID;
	unsigned int slot = 0;
	bool found = false;
	for (unsigned int g = 0; g < pbk->AllocationGroupCount; g++) {
		if (pbk->GC_wf[g] != nullptr && pbk->GC_wf[g]->BlockID == sealed_id) { slot = g; found = true; break; }
	}
	if (!check(found, "FDP INITIALLY_ISOLATED: the GC allocation lands on a GC frontier")) {
		delete tr;
		return;
	}
	BlockPoolSlotType* before = pbk->GC_wf[slot];
	before->Current_page_write_index = kPages - kBundle + 1;
	delete tr;
	tr = allocateOne(bm, GC, 1);

	bm.SealOneShotWordline(tr, kBundle);

	check(pbk->GC_wf[slot] != before,
		"FDP INITIALLY_ISOLATED: the seal acts on the frontier the allocator used, so it "
		"fills this one and takes a replacement (N-57)");
	check(before->Current_page_write_index == kPages,
		"FDP INITIALLY_ISOLATED: the sealed frontier is left full",
		"write index " + std::to_string(before->Current_page_write_index));
	check(pbk->GC_wf[slot]->Current_page_write_index == 0,
		"FDP INITIALLY_ISOLATED: the replacement frontier starts empty",
		"write index " + std::to_string(pbk->GC_wf[slot]->Current_page_write_index));
	delete tr;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	struct Case { Frontier f; const char* name; bool mapping; } cases[] = {
		{ DATA,        "Data_wf",        false },
		{ GC,          "GC_wf",          false },
		{ TRANSLATION, "Translation_wf", true  },
	};

	for (const Case& c : cases) {
		SSD_Components::FlashBlockManagerMultiStream bm(
			nullptr, /*max_erase*/ 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		StubGcUnit gc(&bm);
		bm.SetGCAndWLUnit(&gc);
		runScenario(bm, std::string("MultiStream ") + c.name, c.f, 0, c.mapping,
			/*check_fdp_identity*/ false);
	}
	for (const Case& c : cases) {
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED);
		StubGcUnit gc(&bm);
		bm.SetGCAndWLUnit(&gc);
		runScenario(bm, std::string("FDP ") + c.name, c.f, 1, c.mapping,
			/*check_fdp_identity*/ true);
	}

	runInitiallyIsolatedNonReplacement();

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
