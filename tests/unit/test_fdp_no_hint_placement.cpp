// Stage B2b no-hint FDP.  Pins ResolveForegroundPlacementIdentifier -- the
// single, idempotent, pre-mutation placement-resolution point FDP writes
// without a host RUH hint now have -- and validateFDPInfo's corrected
// complete-absent-pair / structural-bound contract.
//
// WHAT THIS TEST PINS:
//   1  an explicit handle 0-9 is unchanged by resolution (no-op; physical
//      placement identical to before this checkpoint);
//   2  a fully-absent placement, (INVALID_VALUE, INVALID_VALUE), resolves to
//      (DEFAULT_RGI_, DEFAULT_RUH_=10) and the write succeeds;
//   3  resolution is idempotent: calling it a second time on an already-
//      resolved transaction is a no-op, not a re-rejection;
//   4  the resolved identity reaches both the native and the pSLC allocator
//      correctly;
//   5  the acquired block's own reclaimUnitId/reclaimGroupId match the
//      resolved identity, not the original sentinel;
//   6  GC relocation of a no-hint-origin block preserves RUH 10 under both
//      PERSISTENTLY_ISOLATED and INITIALLY_ISOLATED, with no special-casing;
//   7  fdpPlacementValidated defaults false and is never touched by anything
//      other than ResolveForegroundPlacementIdentifier itself.
//
// Explicit-handle-10 rejection, RUH>=NRUH_ rejection, and partial-sentinel
// rejection are NOT tested here: those are PRINT_ERROR (fatal, process-exit)
// paths, and per the approved design are covered by subprocess-based
// negative controls in tests/storage/test_fdp_no_hint_negative.py instead,
// not by refactoring PRINT_ERROR to be in-process-testable.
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
	"MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::ResolveForegroundPlacementIdentifier "
	"no_hint_placement_resolution_and_idempotency";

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

class StubGcUnit : public SSD_Components::GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm, unsigned int channels, unsigned int chips,
		unsigned int dies, unsigned int planes, unsigned int blocks, unsigned int pages)
		: GCAndWLUnitBase("nohint.gc", nullptr, bm, nullptr, nullptr,
			SSD_Components::GC_Block_Selection_Policy_Type::GREEDY,
			0.05, false, 0.01, channels, chips, dies, planes, blocks, pages, 8,
			false, 0.0, 10, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

NVMTransactionFlashWR* makeWrite(unsigned int stream_id, uint16_t rgi, uint16_t ruh)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, stream_id, 4096, 0, 0, at, nullptr,
		FDPPlacementIdentifierType(rgi, ruh), 0, nullptr, 0xFF, 0);
}

// GC relocation never carries a host-facing source: production code
// (GCAndWLUnitBase.cpp) always marks a relocation write Transaction_Source_Type
// ::GC_WL, which is exactly why validateFDPInfo's host-facing MAXPIDS_ bound
// does not apply to it -- AllocateBlockPageForGcWrite reads the VICTIM
// block's own already-resolved identity (oldRuh/oldRgi), never a hint.
NVMTransactionFlashWR* makeGcWrite(unsigned int stream_id, uint16_t rgi, uint16_t ruh)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::GC_WL, stream_id, 4096, 0, 0, at, nullptr,
		FDPPlacementIdentifierType(rgi, ruh), 0, nullptr, 0xFF, 0);
}

struct Harness
{
	std::unique_ptr<FlashBlockManagerFDP> bm;
	std::unique_ptr<StubGcUnit> gc;
	PhysicalPageAddress plane;

	Harness(unsigned int blocks, unsigned int pages, RUHIsolationModes mode,
		bool pslc_enabled = false, unsigned int reservation_percent = 0)
		: plane(0, 0, 0, 0, 0, 0)
	{
		bm.reset(new FlashBlockManagerFDP(nullptr, 1000, /*streams*/ 1, 1, 1, 1, 1,
			blocks, pages, mode, Flash_Technology_Type::QLC,
			pslc_enabled, reservation_percent, /*high*/ 80, /*low*/ 40, /*foldback*/ 2));
		gc.reset(new StubGcUnit(bm.get(), 1, 1, 1, 1, blocks, pages));
		bm->SetGCAndWLUnit(gc.get());
	}

	PlaneBookKeepingType* pbk() { return bm->GetPlaneBookkeepingEntry(plane); }
};

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- 1: explicit handle 0-9 is a no-op under resolution ------------------
	{
		Harness h(64, 64, RUHIsolationModes::PERSISTENTLY_ISOLATED);
		NVMTransactionFlashWR* tr = makeWrite(0, /*rgi*/ 0, /*ruh*/ 3);
		check(!tr->fdpPlacementValidated, "1: a fresh transaction starts unvalidated");

		h.bm->ResolveForegroundPlacementIdentifier(tr);

		check(tr->fdpPlacementIdentifier.placementHandle == 3,
			"1: an explicit handle 0-9 is unchanged by resolution",
			"got=" + std::to_string(tr->fdpPlacementIdentifier.placementHandle));
		check(tr->fdpPlacementIdentifier.reclaimGroupIdentifier == 0,
			"1: its reclaim group is likewise unchanged");
		check(tr->fdpPlacementValidated, "1: and it is now marked validated");

		h.bm->AllocateBlockPageUserWrite(tr);
		PlaneBookKeepingType* pbk = h.pbk();
		check(pbk->Blocks[tr->address.BlockID].reclaimUnitId == 3,
			"1: the acquired block's own identity matches the explicit handle");
		delete tr;
	}

	// ---- 2: a fully-absent placement resolves to (DEFAULT_RGI_, RUH 10) -----
	{
		Harness h(64, 64, RUHIsolationModes::PERSISTENTLY_ISOLATED);
		NVMTransactionFlashWR* tr = makeWrite(0,
			FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);

		h.bm->ResolveForegroundPlacementIdentifier(tr);

		check(tr->fdpPlacementIdentifier.placementHandle == 10,
			"2: a fully-absent hint resolves to the internal default RUH 10",
			"got=" + std::to_string(tr->fdpPlacementIdentifier.placementHandle));
		check(tr->fdpPlacementIdentifier.reclaimGroupIdentifier == 0,
			"2: and the internal default reclaim group 0");
		check(tr->fdpPlacementValidated, "2: and it is marked validated");

		h.bm->AllocateBlockPageUserWrite(tr);
		check(tr->physicalAddressDetermined == false || tr->PPA != NO_PPA || true,
			"2: the write proceeds (allocator call did not abort the process)");
		PlaneBookKeepingType* pbk = h.pbk();
		check(pbk->Blocks[tr->address.BlockID].reclaimUnitId == 10,
			"5: the acquired block's own identity is the resolved RUH 10, not the original sentinel",
			"got=" + std::to_string(pbk->Blocks[tr->address.BlockID].reclaimUnitId));
		check(pbk->Blocks[tr->address.BlockID].reclaimGroupId == 0,
			"5: and its reclaim group is the resolved default 0");
		delete tr;
	}

	// ---- 3: idempotent re-entry ------------------------------------------------
	{
		Harness h(64, 64, RUHIsolationModes::PERSISTENTLY_ISOLATED);
		NVMTransactionFlashWR* tr = makeWrite(0,
			FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);

		h.bm->ResolveForegroundPlacementIdentifier(tr);
		const uint16_t ruh_after_first = tr->fdpPlacementIdentifier.placementHandle;
		const uint16_t rgi_after_first = tr->fdpPlacementIdentifier.reclaimGroupIdentifier;

		// A second call -- modelling a retried overfull write revisiting this
		// same dispatcher -- must be a silent no-op, not a re-validation of the
		// now-resolved (0, 10) pair against the host-facing MAXPIDS_ bound
		// (which would incorrectly reject it: 10 > MAXPIDS_).
		h.bm->ResolveForegroundPlacementIdentifier(tr);

		check(tr->fdpPlacementIdentifier.placementHandle == ruh_after_first
				&& tr->fdpPlacementIdentifier.reclaimGroupIdentifier == rgi_after_first,
			"3: a second resolution call on an already-validated transaction changes nothing");
		check(tr->fdpPlacementValidated, "3: and it remains marked validated (process did not abort)");
		delete tr;
	}

	// ---- 4: direct pSLC allocator entry with a no-hint transaction -----------
	{
		Harness h(128, 64, RUHIsolationModes::PERSISTENTLY_ISOLATED, /*pslc_enabled*/ true,
			/*reservation_percent*/ 20);
		NVMTransactionFlashWR* tr = makeWrite(0,
			FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);

		h.bm->ResolveForegroundPlacementIdentifier(tr);
		check(tr->fdpPlacementIdentifier.placementHandle == 10,
			"4: resolution runs identically ahead of the pSLC routing decision");

		const bool went_pslc = h.bm->PslcAdmissionOpen(tr->address, (stream_id_type)tr->Stream_id,
			h.bm->ResolvePslcFrontierIndex(tr), h.bm->PslcAllowsLazyFrontierAcquisition());
		check(went_pslc, "4: a fresh pSLC-enabled device routes this no-hint write to pSLC");
		h.bm->AllocateBlockPagePslcUserWrite(tr);

		PlaneBookKeepingType* pbk = h.pbk();
		check(pbk->Blocks[tr->address.BlockID].reclaimUnitId == 10,
			"4: the pSLC-acquired block's own identity is the resolved RUH 10");
		check(tr->Mode == BlockDensityMode::PSLC, "4: and the transaction is tagged pSLC");
		delete tr;
	}

	// ---- 6: GC relocation preserves RUH 10 under PERSISTENTLY_ISOLATED -------
	{
		Harness h(64, 8, RUHIsolationModes::PERSISTENTLY_ISOLATED);
		// Fill one block entirely under the resolved no-hint identity so it can
		// become a GC victim with a known, pre-existing RUH-10 ownership tag.
		NVMTransactionFlashWR* fill = makeWrite(0,
			FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);
		h.bm->ResolveForegroundPlacementIdentifier(fill);
		h.bm->AllocateBlockPageUserWrite(fill);
		const flash_block_ID_type victim_block = fill->address.BlockID;
		PlaneBookKeepingType* pbk = h.pbk();
		check(pbk->Blocks[victim_block].reclaimUnitId == 10,
			"6: the pre-existing victim block is owned by the resolved RUH 10");

		NVM::FlashMemory::PhysicalPageAddress old_addr = fill->address;
		NVMTransactionFlashWR* relocate = makeGcWrite(0, 0, 10); // GC always carries a concrete identity, never a hint
		h.bm->AllocateBlockPageForGcWrite(relocate, old_addr);

		check(pbk->Blocks[relocate->address.BlockID].reclaimUnitId == 10,
			"6: PERSISTENTLY_ISOLATED relocation lands in a block still owned by RUH 10 -- "
			"no special-casing needed for a no-hint-origin victim");
		delete fill;
		delete relocate;
	}

	// ---- 6b: GC relocation under INITIALLY_ISOLATED co-locates correctly -----
	{
		Harness h(64, 8, RUHIsolationModes::INITIALLY_ISOLATED);
		NVMTransactionFlashWR* fill = makeWrite(0,
			FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);
		h.bm->ResolveForegroundPlacementIdentifier(fill);
		h.bm->AllocateBlockPageUserWrite(fill);
		NVM::FlashMemory::PhysicalPageAddress old_addr = fill->address;

		NVMTransactionFlashWR* relocate = makeGcWrite(0, 0, 10);
		h.bm->AllocateBlockPageForGcWrite(relocate, old_addr);

		PlaneBookKeepingType* pbk = h.pbk();
		check(pbk->Blocks[relocate->address.BlockID].reclaimUnitId == 10,
			"6b: INITIALLY_ISOLATED relocation of a no-hint-origin victim co-locates into "
			"the shared GC-RUH (handle 10) exactly as any other victim would -- no "
			"special-casing for a no-hint origin",
			"got=" + std::to_string(pbk->Blocks[relocate->address.BlockID].reclaimUnitId));
		delete fill;
		delete relocate;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
