// M2.7 Checkpoint B -- the PSLC_Data_wf allocation shell on
// FlashBlockManagerFDP, and the PslcAdmissionOpen signature extension that
// will let Checkpoint C address it. See docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md
// Sec 9 Checkpoint B for the approved scope this test pins.
//
// WHAT THIS CHECKPOINT DOES NOT DO.  No physical pSLC block is ever carved
// out of FDP's native pool here (that is Checkpoint C's own scope, per the
// architecture document), and no frontier is ever acquired for any RUH. This
// test's job is narrower: confirm the shell is allocated with the right
// shape, confirm it is completely inert (every slot null, admission closed
// for every RUH, PSLC_Free_block_pool empty), and confirm turning
// pslc_enabled on for an FDP manager changes NOTHING about its existing,
// already-qualified native behavior -- the byte-identical guarantee
// Checkpoint B's own regression gate requires.
//
// WHY THIS CONSTRUCTS FlashBlockManagerFDP DIRECTLY, NOT THROUGH THE REAL
// BUILDER.  StorageSubsystemBuilder.cpp's own FDP branch still refuses
// pSLC_Enabled=true with an explicit PRINT_ERROR (Checkpoint A's guard,
// deliberately kept through Checkpoint B -- see that file's own comment):
// Checkpoint B alone does not make FDP+pSLC safe to run end-to-end, since no
// block is ever acquired. The new pslc_enabled/pslc_reservation_percent/...
// constructor parameters this checkpoint adds are therefore unreachable from
// the CLI/integration path by design, and are exercised here the same way
// test_fdp_initial_isolation_seal.cpp already exercises FlashBlockManagerFDP
// directly: as a unit under test, bypassing the builder entirely.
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
	"MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::initializeBookkeepingData "
	"pslc_data_wf_shell_allocated_and_inert";

// kStreams=1: FDP's existing, unchanged-by-this-checkpoint native frontier
// setup eagerly takes 3 blocks (Data_wf/Translation_wf/GC_wf) per (stream,
// RUH) pair -- streams * HANDLE_COUNT * 3 must not exceed kBlocks, a
// pre-existing resource requirement of FDP's own native design, not
// something this checkpoint introduces or changes.
const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 64;

// Mirrors FDPPlacementIdentifierType::HANDLE_COUNT (public) and
// FlashBlockManagerFDP's own private NRG_ == 1 (confirmed by source
// inspection, not guessed) -- the same "mirror a private constant" pattern
// test_fdp_initial_isolation_seal.cpp already uses for kDefaultRuh.
const unsigned int kNrg = 1;
const unsigned int kNruh = FDPPlacementIdentifierType::HANDLE_COUNT;
const unsigned int kExpectedAllocationGroupCount = kNrg * kNruh * kStreams;

// FlashBlockManagerFDP::managementId's own formula (private; replicated here
// the same way, since NRG_ == 1 makes rgi irrelevant to the arithmetic).
unsigned int managementIdMirror(unsigned int stream_id, unsigned int ruh)
{
	return stream_id * (kNrg * kNruh) + ruh;
}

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

// A write frontier rollover calls into the GC unit to check native GC
// admission, so one has to exist; nothing this test asserts depends on it.
class StubGcUnit : public SSD_Components::GCAndWLUnitBase
{
public:
	StubGcUnit(FlashBlockManagerBase* bm)
		: GCAndWLUnitBase("m27b.gc", nullptr, bm, nullptr, nullptr,
			SSD_Components::GC_Block_Selection_Policy_Type::GREEDY,
			0.05, false, 0.01, kChannels, kChips, kDies, kPlanes, kBlocks, kPages, 8,
			false, 0.0, 1, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const NVM::FlashMemory::PhysicalPageAddress&) override {}
};

NVMTransactionFlashWR* makeUserWrite(unsigned int stream_id, uint16_t ruh)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, stream_id, 4096, 0, 0, at, nullptr,
		FDPPlacementIdentifierType(0, ruh), 0, nullptr, 0xFF, 0);
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- Part 1.  pslc_enabled left at its default (false), exactly the
	// production StorageSubsystemBuilder.cpp call site today -- existing
	// behavior must be completely unaffected by this checkpoint's new,
	// trailing, defaulted constructor parameters merely existing. ------------
	{
		FlashBlockManagerFDP bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kBlocks, kPages, RUHIsolationModes::PERSISTENTLY_ISOLATED);
		StubGcUnit gc(&bm);
		bm.SetGCAndWLUnit(&gc);

		check(!bm.PslcEnabled(),
			"default construction (no new args): PslcEnabled() is false, byte-identical to "
			"before this checkpoint");

		PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
		PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);
		check(pbk->PSLC_Data_wf == nullptr,
			"default construction: PSLC_Data_wf is left null, exactly as before this checkpoint");

		// A plain native user write still works, unaffected.
		NVMTransactionFlashWR* tr = makeUserWrite(0, 3);
		bm.AllocateBlockPageUserWrite(tr);
		check(tr->address.BlockID < kBlocks,
			"default construction: an ordinary FDP user write still allocates successfully");
		delete tr;
	}

	// ---- Part 2.  pslc_enabled=true, exercising the new shell directly. -----
	{
		FlashBlockManagerFDP bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kBlocks, kPages, RUHIsolationModes::PERSISTENTLY_ISOLATED,
			Flash_Technology_Type::QLC,
			/*pslc_enabled=*/true, /*pslc_reservation_percent=*/10,
			/*pslc_fold_high_watermark_percent=*/80, /*pslc_fold_low_watermark_percent=*/40,
			/*pslc_foldback_reserve_blocks_per_plane=*/2);
		StubGcUnit gc(&bm);
		bm.SetGCAndWLUnit(&gc);

		check(bm.PslcEnabled(), "pslc_enabled=true: PslcEnabled() reports true");

		PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
		PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(plane);

		check(pbk->AllocationGroupCount == kExpectedAllocationGroupCount,
			"pslc_enabled=true: AllocationGroupCount is NRG_*NRUH_*streams, unchanged from the "
			"value FDP's own native frontier setup already computed",
			"got " + std::to_string(pbk->AllocationGroupCount) + ", want "
				+ std::to_string(kExpectedAllocationGroupCount));

		check(pbk->PSLC_Data_wf != nullptr,
			"pslc_enabled=true: PSLC_Data_wf is allocated (non-null)");

		bool every_slot_null = true;
		std::string nonnull_slots;
		for (unsigned int i = 0; i < pbk->AllocationGroupCount; i++) {
			if (pbk->PSLC_Data_wf != nullptr && pbk->PSLC_Data_wf[i] != nullptr) {
				every_slot_null = false;
				nonnull_slots += " " + std::to_string(i);
			}
		}
		check(every_slot_null,
			"pslc_enabled=true: every PSLC_Data_wf slot is null -- no frontier acquired, no "
			"eager allocation to any RUH (D2)",
			nonnull_slots.empty() ? "" : "non-null at:" + nonnull_slots);

		// M2.7 Checkpoint C note: this checkpoint's own carve-out now
		// populates PSLC_Free_block_pool -- Checkpoint B's own assertion here
		// ("the pool stays empty, nothing acquired yet") was specific to
		// Checkpoint B's narrower scope and is superseded, not contradicted:
		// the shell (PSLC_Data_wf, all slots null) this test was written to
		// pin is still exactly as it was; only the POOL's own population,
		// which was always Checkpoint C's documented scope, has changed.
		// GetPslcReservedBlocksPerPlane() mirrors
		// PslcCapacity::ReservedBlocksPerPlane(kBlocks, 10) -- the same
		// formula FlashBlockManagerMultiStream's own carve-out already uses
		// and docs/pslc/PSLC_FEATURE_GUIDE.md's own worked example confirms
		// (64 blocks, 10% -> 7 reserved).
		const unsigned int reserved = bm.GetPslcReservedBlocksPerPlane();
		check(reserved > 0, "pslc_enabled=true: a nonzero number of blocks was reserved",
			"reserved=" + std::to_string(reserved));
		check(pbk->PSLC_Free_block_pool.size() == reserved,
			"pslc_enabled=true: PSLC_Free_block_pool holds exactly the reserved count -- "
			"Checkpoint C's carve-out ran",
			"pool=" + std::to_string(pbk->PSLC_Free_block_pool.size()) + " reserved="
				+ std::to_string(reserved));

		// Every RUH: the unmodified 2-argument call (byte-identical signature
		// existing callers use) still reports closed -- it never passes
		// allow_frontier_acquisition, so it is unaffected by the pool now
		// having blocks in it. The new 4-argument form, with frontier
		// acquisition explicitly allowed, now correctly reports OPEN for
		// every RUH, since the shared pool genuinely has blocks available --
		// even though no RUH's own PSLC_Data_wf slot has been populated yet
		// (confirmed null above): admission and acquisition are deliberately
		// separate queries.
		bool all_closed_2arg = true, all_open_4arg = true;
		std::string open_2arg, closed_4arg;
		for (unsigned int stream_id = 0; stream_id < kStreams; stream_id++) {
			for (unsigned int ruh = 0; ruh < kNruh; ruh++) {
				const unsigned int idx = managementIdMirror(stream_id, ruh);
				if (bm.PslcAdmissionOpen(plane, (stream_id_type)stream_id)) {
					all_closed_2arg = false;
					open_2arg += " s" + std::to_string(stream_id) + "r" + std::to_string(ruh);
				}
				if (!bm.PslcAdmissionOpen(plane, (stream_id_type)stream_id,
					(int)idx, /*allow_frontier_acquisition=*/true)) {
					all_open_4arg = false;
					closed_4arg += " s" + std::to_string(stream_id) + "r" + std::to_string(ruh)
						+ "(idx" + std::to_string(idx) + ")";
				}
			}
		}
		check(all_closed_2arg,
			"pslc_enabled=true: PslcAdmissionOpen's unmodified 2-argument form reports closed "
			"for every (stream, RUH) -- it never opts into the new pool-aware semantics",
			open_2arg.empty() ? "" : "reported open:" + open_2arg);
		check(all_open_4arg,
			"pslc_enabled=true: PslcAdmissionOpen with allow_frontier_acquisition=true reports "
			"OPEN for every (stream, RUH), now that the shared pool genuinely has blocks "
			"available -- Checkpoint C's own carve-out makes this the correct answer",
			closed_4arg.empty() ? "" : "reported closed:" + closed_4arg);

		// Regression safety: turning pslc_enabled on with the carve-out now
		// active still leaves the NATIVE allocator fully functional -- the
		// reserved blocks came only from the pool this test's own native
		// frontier setup never drew from.
		NVMTransactionFlashWR* tr = makeUserWrite(0, 3);
		bm.AllocateBlockPageUserWrite(tr);
		check(tr->address.BlockID < kBlocks,
			"pslc_enabled=true: an ordinary FDP user write still allocates successfully on a "
			"native block");
		check(pbk->Blocks[tr->address.BlockID].Mode != BlockDensityMode::PSLC,
			"pslc_enabled=true: that ordinary write landed on a NATIVE-tagged block, never a "
			"PSLC-tagged one -- the native allocator never dips into the pSLC pool");
		delete tr;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
