// M2.5 Checkpoint 4 (Stage 5) -- concurrency safety of a real, in-flight
// fold-back migration, driven through the same real production stack as
// test_pslc_foldback_migration.cpp.
//
// WHAT THIS FILE PINS:
//   - while a fold-back episode's reads are in flight (submitted, not yet
//     completed), every LPA it is migrating is genuinely locked
//     (isLpaLockedForGc) -- the SAME Locked_LPAs set and SetBarrierFor
//     AccessingLpa/RemoveBarrierForAccessingLpa primitives native GC already
//     uses and this project's own existing suite (test_overfull_drain_gc_
//     barrier.cpp et al.) already proves correct, so what is specifically
//     new here is confirming fold-back's OWN call to the shared
//     SetBarrierForAccessingPhysicalBlock genuinely populates it;
//   - an LPA NOT involved in that same episode is never locked -- the
//     barrier is per-LPA, not per-block or per-device;
//   - once the episode completes, every LPA it locked is unlocked again,
//     with none left stranded;
//   - Stage 3's reservation ceiling, set to zero, defers an otherwise-
//     eligible victim WITHOUT taking any LPA lock at all and WITHOUT
//     marking the block as having an ongoing GC/WL episode -- "defer the
//     migration without holding an LPA lock" verified directly, not assumed
//     from the implementation reading.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "GCAndWLUnitPageLevel.h"
#include "FTL.h"
#include "TSUPriorityOutOfOrder.h"
#include "FlashChip.h"
#include "ONFIChannelNVDDR2.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PslcCapacityModel.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::GCAndWLUnitPageLevel;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::TSUPriorityOutOfOrder;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::isLpaLockedForGc "
	"a_real_inflight_foldback_episode_locks_only_its_own_lpas_and_releases_them_on_completion";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
		++failures;
	}
}

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 8, kPages = 24, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
const unsigned int kReservationPercent = 25;
const unsigned int kFoldHighWatermark = 50;
const unsigned int kFoldLowWatermark = 20;

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
	out.push_back(one);
	return out;
}

LogicalAddressPartition partitionForDevice()
{
	return LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
		kChannels, kChips, kDies, kPlanes,
		assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
		kBlocks, kPages, kSectorsPerPage, kOverprovisioning);
}

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(const std::string& tag, FTL* ftl, SSD_Components::FlashBlockManagerBase* bm, NVMPHYONFINVDDR2* phy,
		unsigned int pslc_pct)
		: AddressMappingUnitPageLevel(tag + ".amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, pslc_pct, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
	using AddressMappingUnitPageLevel::isLpaLockedForGc;
	using AddressMappingUnitPageLevel::domains;

	PPA_type mappedPpa(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, 0), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

// Builds and wires one complete rig; a fresh one per section keeps each
// scenario's state independent, matching this file's own per-section
// structure rather than reusing one rig across adversarial scenarios.
struct Rig
{
	DeviceStats& stats;
	FlashChip chip;
	FlashChip** chips;
	ONFIChannelNVDDR2* channel;
	ONFIChannelBase** channels;
	NVMPHYONFINVDDR2 controller;
	FlashBlockManagerMultiStream bm;
	FTL ftl;
	TSUPriorityOutOfOrder tsu;
	AmuProbe amu;
	GCAndWLUnitPageLevel gc;

	Rig(const std::string& tag, unsigned int foldbackReserveBlocksPerPlane)
		: stats(newDeviceStats()),
		  chip(tag + ".chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		       readLatencies(), /*oneShotProgramLatency*/ 8000, programLatencies(),
		       /*eraseLatency*/ 300000, /*suspendProgram*/ 100, /*suspendErase*/ 100,
		       /*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0, /*commProtocolDelayErase*/ 0,
		       /*pslcRead*/ 500, /*pslcProgram*/ 1000, /*pslcErase*/ 40000),
		  chips(new FlashChip*[1]{ &chip }),
		  channel(new ONFIChannelNVDDR2(0, 1, chips, /*ChannelWidth*/ 1)),
		  channels(new ONFIChannelBase*[1]{ channel }),
		  controller(tag + ".controller", channels, 1, 1, kDies, kPlanes, stats),
		  bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		     Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent,
		     kFoldHighWatermark, kFoldLowWatermark, foldbackReserveBlocksPerPlane),
		  ftl(tag + ".ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats),
		  tsu(tag + ".tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		      kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, /*oneShot*/ false),
		  amu(tag, &ftl, &bm, &controller, kReservationPercent),
		  gc(tag + ".gc", &amu, &bm, &tsu, &controller,
		     GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
		     kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		     false, 0.0, stats, /*max_ongoing_gc_reqs_per_plane*/ 4,
		     false, false, 100000, 1)
	{
		Simulator->AddObject(&chip);
		Simulator->AddObject(&controller);
		Simulator->AddObject(&tsu);
		Simulator->AddObject(&amu);
		Simulator->AddObject(&gc);
		bm.SetGCAndWLUnit(&gc);
		ftl.BlockManager = &bm;
		ftl.TSU = &tsu;
		ftl.Address_Mapping_Unit = &amu;
		ftl.GC_and_WL_Unit = &gc;
		Simulator->StartSimulation();
		// Registered AFTER the StartSimulation() call above, which is what
		// sets up every object's own SetupTriggers() for the first time
		// (including gc's own ConnectToTransactionServicedSignal) -- so for
		// any future completion, gc's handler always runs first and this one
		// second, observing post-selection state, never pre-selection state.
		controller.ConnectToTransactionServicedSignal(&Rig::stopOnNextCompletion, this);
	}

	// Simulator is a process-wide singleton Engine, so a second Rig built
	// later in the SAME process must not find this one's objects still in
	// its _ObjectList -- AddObject never implicitly removes anything, and a
	// stale pointer into an already-destroyed object is exactly the kind of
	// fault ("Pure virtual function called!") this destructor exists to
	// prevent.
	~Rig()
	{
		Simulator->RemoveObject(&chip);
		Simulator->RemoveObject(&controller);
		Simulator->RemoveObject(&tsu);
		Simulator->RemoveObject(&amu);
		Simulator->RemoveObject(&gc);
	}

	static sim_time_type* readLatencies()
	{
		static sim_time_type v[4] = { 1000, 1000, 1000, 1000 };
		return v;
	}
	static sim_time_type* programLatencies()
	{
		static sim_time_type v[4] = { 2000, 2000, 2000, 2000 };
		return v;
	}

	// Allocates and submits a write but does NOT drain it -- the caller
	// inspects lock state between submission and completion.
	void submitOnly(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
	}

	void drain() { Simulator->StartSimulation(); }

	/* M2.7 Checkpoint E.  CheckFoldbackRequired can now select a victim,
	 * lock it, and submit its migration reads on a pSLC program's own
	 * COMPLETION (not only on the next write's own issuance) -- so the
	 * selection this file wants to inspect mid-flight can itself happen
	 * INSIDE a drain() call, with the newly-submitted reads scheduled to
	 * complete later in that SAME call (Simulator::StartSimulation runs
	 * until the event queue is empty; it has no partial-drain option).
	 * This stops it exactly one event-queue timestamp early: Simulator::
	 * StopSimulation() (Engine.cpp) is checked at the top of EACH
	 * timestamp's own iteration, so setting it from a handler that itself
	 * runs ONLY after GCAndWLUnitBase::handleTransactionServicedSignalFromPHY
	 * has already processed the SAME completion (handlers run in
	 * ConnectToTransactionServicedSignal's own registration order, and this
	 * one is registered after gc's) breaks the loop after the triggering
	 * write's own completion (and whatever synchronous selection/locking/
	 * read-submission it caused) but strictly before the newly-submitted
	 * reads' own, later-timestamped completion is ever reached. No new
	 * production code, no polling, no simulated-time delay -- the same
	 * signal every other listener here already connects to, and the engine's
	 * own, pre-existing stop primitive. */
	bool stopRequested = false;
	static void stopOnNextCompletion(void* context, SSD_Components::NVMTransactionFlash*)
	{
		Rig* self = static_cast<Rig*>(context);
		if (self->stopRequested) {
			Simulator->StopSimulation();
			self->stopRequested = false;
		}
	}
	// Drains exactly far enough to process the next transaction completion
	// (and whatever it synchronously causes) and no further -- leaving
	// anything THAT completion newly submitted outstanding, not drained.
	void drainOneCompletion()
	{
		stopRequested = true;
		Simulator->StartSimulation();
		Simulator->ResumeSimulation();
	}
};

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
	const unsigned int effective_cap = kPages / bits;  // 6
	PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

	// =======================================================================
	// Section 1: an in-flight fold-back episode locks exactly its own LPAs,
	// and only while the reads it submitted are still outstanding.
	// =======================================================================
	{
		Rig rig("fbc1", /*foldbackReserveBlocksPerPlane*/ 2);

		// Fill the first pSLC block (LPA 100-105), closing admission at the
		// high watermark -- same setup as test_pslc_foldback_migration.cpp.
		// The LAST of the six is held outstanding (submitOnly, no drain):
		// admission closes at ITS OWN issuance regardless, but its own
		// Ongoing_user_program_count stays nonzero until drained -- which
		// this section controls explicitly below, so fold-back cannot react
		// to this write's completion (now that CheckFoldbackRequired also
		// rechecks on pSLC program completion -- M2.7 Checkpoint E) before
		// the overwrite below has invalidated LPA 100 first. ---------------
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			NVMTransactionFlashWR* w = makeWrite(100 + i);
			rig.submitOnly(w, plane0);
			rig.drain();
		}
		NVMTransactionFlashWR* last_fill = makeWrite(100 + effective_cap - 1);
		rig.submitOnly(last_fill, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "setup: admission closed at the high watermark");

		// Confirm no LPA in this range is locked BEFORE the triggering write.
		for (unsigned int i = 0; i < effective_cap; i++) {
			check(!rig.amu.isLpaLockedForGc(0, 100 + i),
				"before: LPA " + std::to_string(100 + i) + " is not locked (no episode running yet)");
		}

		// The overwrite of LPA 100 invalidates the old pSLC copy SYNCHRONOUSLY
		// (at allocation time, regardless of when either write's own program
		// completes) and, via the native-bypass path's own issuance-time
		// trigger, attempts CheckFoldbackRequired immediately -- deferred for
		// now, since the block's held-back last fill write is still
		// outstanding. WITHOUT draining either yet. ------------------------
		NVMTransactionFlashWR* overwrite = makeWrite(100);
		rig.submitOnly(overwrite, plane0);

		// Advance exactly one transaction completion: the held-back last
		// fill write's own program finishes, its Ongoing_user_program_count
		// reaches zero, and CheckFoldbackRequired's completion-triggered
		// recheck (M2.7 Checkpoint E) now finds LPA 100 already invalid (the
		// overwrite's allocation above already applied that, before this
		// call) -- selecting the block, reserving native capacity, and
		// submitting one read per still-valid page (101-105), synchronously,
		// within this same completion. drainOneCompletion() stops the event
		// loop immediately after that -- before those newly-submitted reads'
		// own, later completion is ever reached. ----------------------------
		rig.drainOneCompletion();

		// ---- Mid-flight: the 5 migrated LPAs must be locked RIGHT NOW,
		// before this test ever calls a further, unrestricted drain(). ------
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(rig.amu.isLpaLockedForGc(0, 100 + i),
				"mid-flight: LPA " + std::to_string(100 + i) + " IS locked while its fold-back read is outstanding");
		}
		// LPA 100 itself was already invalidated (not migrated -- it is the
		// LPA the overwrite itself superseded) and must NOT be locked.
		check(!rig.amu.isLpaLockedForGc(0, 100),
			"mid-flight: LPA 100 (invalidated by the overwrite itself, not migrated) is not locked");
		// An unrelated LPA, never written at all, is never touched by this
		// episode's own barrier -- the lock is per-LPA, not per-block.
		check(!rig.amu.isLpaLockedForGc(0, 200),
			"mid-flight: an unrelated, never-written LPA is not locked by this episode");

		rig.drain();

		// ---- After completion: every LPA this episode locked is unlocked
		// again, none left stranded. -------------------------------------------
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(!rig.amu.isLpaLockedForGc(0, 100 + i),
				"after: LPA " + std::to_string(100 + i) + " is unlocked once migration completes");
		}
		check(rig.stats.Total_foldback_victims == 1, "after: exactly one fold-back episode ran");
	}

	// =======================================================================
	// Section 2 (Stage 3): a zero-block reservation ceiling defers an
	// otherwise-eligible victim WITHOUT taking any LPA lock and WITHOUT
	// marking the block as having an ongoing episode.
	// =======================================================================
	{
		Rig rig("fbc2", /*foldbackReserveBlocksPerPlane*/ 0);

		for (unsigned int i = 0; i < effective_cap; i++) {
			NVMTransactionFlashWR* w = makeWrite(100 + i);
			rig.submitOnly(w, plane0);
			rig.drain();
		}
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "setup: admission closed at the high watermark");

		NVMTransactionFlashWR* overwrite = makeWrite(100);
		rig.submitOnly(overwrite, plane0);
		rig.drain();

		check(rig.stats.Total_foldback_reservation_denied >= 1,
			"Stage 3: the reservation ceiling of zero denies the otherwise-eligible victim",
			"Total_foldback_reservation_denied=" + std::to_string(rig.stats.Total_foldback_reservation_denied));
		check(rig.stats.Total_foldback_victims == 0,
			"Stage 3: no victim was admitted -- the episode never started");
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(!rig.amu.isLpaLockedForGc(0, 100 + i),
				"Stage 3: LPA " + std::to_string(100 + i) + " was never locked -- deferred without "
				"holding an LPA lock, exactly as required");
		}
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		check(!pbke->Blocks[6].Has_ongoing_gc_wl,
			"Stage 3: the candidate block is not marked as having an ongoing episode -- "
			"the deferral touched no state at all, so a later retry starts clean");
		check(pbke->Ongoing_erase_operations.empty(),
			"Stage 3: no erase was registered as ongoing for the deferred candidate");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
