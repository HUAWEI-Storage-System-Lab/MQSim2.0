// M2.7 Checkpoint E -- deterministic, targeted tests for the completion-
// triggered fold-back recheck mechanism itself (GCAndWLUnitBase::
// CheckFoldbackRequired's new PslcFoldbackAwaitingProgramCompletion flag,
// consumed by handleTransactionServicedSignalFromPHY). Unlike the five
// historical tests (which exercise this mechanism incidentally, as part of
// proving older, broader invariants), every section here reads the
// mechanism's own state directly and pins exactly one of the ten properties
// the repair must hold:
//
//   1. Reclamation can remain blocked while a program is outstanding.
//   2. The final relevant completion causes another check.
//   3. Fold-back starts without another host write.
//   4. Repeated completions cannot schedule the same victim twice.
//   5. No recheck when a recheck is not required.
//   6. An overwrite before migration invalidates correctly.
//   7. An overwrite during migration obeys the LPA barrier.
//   8. Reclaimed blocks return to the free pool.
//   9. FDP placement identities are preserved through a completion-
//      triggered episode.
//  10. No test helper submits a transaction more than once, even when a
//      completion-triggered episode is concurrently in flight.
//
// Sections 1-8 and 10 drive the same real, unstubbed MultiStream stack
// (FlashChip/ONFIChannelNVDDR2/NVMPHYONFINVDDR2/TSUPriorityOutOfOrder/FTL/
// AddressMappingUnitPageLevel/FlashBlockManagerMultiStream/
// GCAndWLUnitPageLevel) that test_pslc_foldback_adversarial.cpp's own Rig
// already proved reusable; Section 9 drives the FDP variant
// (FlashBlockManagerFDP) that test_fdp_pslc_foldback_migration.cpp uses.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerFDP.h"
#include "GCAndWLUnitPageLevel.h"
#include "FTL.h"
#include "TSUPriorityOutOfOrder.h"
#include "FlashChip.h"
#include "ONFIChannelNVDDR2.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashWR.h"
#include "NVMTransactionFlashRD.h"
#include "Stats.h"
#include "PslcCapacityModel.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::GCAndWLUnitPageLevel;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::RUHIsolationModes;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::Transaction_Type;
using SSD_Components::TSUPriorityOutOfOrder;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::handleTransactionServicedSignalFromPHY "
	"the_completion_triggered_foldback_recheck_holds_ten_targeted_properties";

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
// Same geometry as test_pslc_foldback_adversarial.cpp: 8 blocks, 25%
// reservation -> 2 pSLC blocks (indices 6 and 7), so filling exactly one
// block lands occupancy at exactly the 50% high watermark.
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

LogicalAddressPartition partitionForDevice(unsigned int blocks)
{
	return LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
		kChannels, kChips, kDies, kPlanes,
		assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
		blocks, kPages, kSectorsPerPage, kOverprovisioning);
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
		unsigned int pslc_pct, bool fdp_enabled, unsigned int blocks)
		: AddressMappingUnitPageLevel(tag + ".amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			blocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, fdp_enabled, newDeviceStats(), partitionForDevice(blocks),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, pslc_pct, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
	using AddressMappingUnitPageLevel::isLpaLockedForGc;
	using AddressMappingUnitPageLevel::AssignPpaAndDispatch;
	using AddressMappingUnitPageLevel::domains;
	using AddressMappingUnitPageLevel::ppaToAddress;

	PPA_type mappedPpa(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa, uint16_t ruh = 0)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, ruh), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

// Builds and wires one complete MultiStream rig, with the same
// drainOneCompletion() primitive test_pslc_foldback_adversarial.cpp's own
// Rig uses: a test-local completion handler, registered AFTER the
// production GC handler, stops the event loop right after the next
// completion (and whatever it synchronously causes) via the engine's
// Stop/ResumeSimulation pair.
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

	Rig(const std::string& tag, unsigned int foldbackReserveBlocksPerPlane,
		unsigned int max_ongoing_gc_reqs_per_plane = 4)
		: stats(newDeviceStats()),
		  chip(tag + ".chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		       readLatencies(), /*oneShotProgramLatency*/ 8000, programLatencies(),
		       /*eraseLatency*/ 300000, /*suspendProgram*/ 100, /*suspendErase*/ 100,
		       /*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0, /*commProtocolDelayErase*/ 0,
		       /*pslcRead*/ 90, /*pslcProgram*/ 0, /*pslcErase*/ 40000),
		  chips(new FlashChip*[1]{ &chip }),
		  channel(new ONFIChannelNVDDR2(0, 1, chips, /*ChannelWidth*/ 1)),
		  channels(new ONFIChannelBase*[1]{ channel }),
		  controller(tag + ".controller", channels, 1, 1, kDies, kPlanes, stats),
		  bm(nullptr, 0, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		     Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent,
		     kFoldHighWatermark, kFoldLowWatermark, foldbackReserveBlocksPerPlane),
		  ftl(tag + ".ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      kSectorsPerPage, 0, 2000, kOverprovisioning, 0, 1, stats),
		  tsu(tag + ".tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		      kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, /*oneShot*/ false),
		  amu(tag, &ftl, &bm, &controller, kReservationPercent, /*fdp_enabled*/ false, kBlocks),
		  gc(tag + ".gc", &amu, &bm, &tsu, &controller,
		     GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
		     kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		     false, 0.0, stats, max_ongoing_gc_reqs_per_plane,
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
		controller.ConnectToTransactionServicedSignal(&Rig::stopOnNextCompletion, this);
	}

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
		static sim_time_type v[4] = { 0, 0, 0, 0 };
		return v;
	}
	static sim_time_type* programLatencies()
	{
		static sim_time_type v[4] = { 2000, 2000, 2000, 2000 };
		return v;
	}

	void submitOnly(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
	}

	void submitThroughBarrierCheck(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.AssignPpaAndDispatch({ (SSD_Components::NVMTransaction*)w });
	}

	void submitWrite(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		submitOnly(w, plane0);
		drain();
	}

	void drain() { Simulator->StartSimulation(); }

	bool stopRequested = false;
	static void stopOnNextCompletion(void* context, SSD_Components::NVMTransactionFlash*)
	{
		Rig* self = static_cast<Rig*>(context);
		if (self->stopRequested) {
			Simulator->StopSimulation();
			self->stopRequested = false;
		}
	}
	void drainOneCompletion()
	{
		stopRequested = true;
		Simulator->StartSimulation();
		Simulator->ResumeSimulation();
	}
};

unsigned int effectiveCap()
{
	const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
	return kPages / bits;  // 6
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	const unsigned int effective_cap = effectiveCap();
	PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

	// =======================================================================
	// Properties 1-4: set up a block that is full and would otherwise be a
	// fold-back victim, except its last constituent write's own program is
	// still outstanding. One shared rig carries all four checks across the
	// SAME episode so property 4 ("repeated completions cannot schedule the
	// same victim twice") observes the episode's later completions too.
	// =======================================================================
	{
		Rig rig("ct1234", /*foldbackReserveBlocksPerPlane*/ 2);

		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill = makeWrite(0 + effective_cap - 1);
		rig.submitOnly(last_fill, plane0);
		check(!rig.bm.PslcAdmissionOpen(plane0, 0), "setup: admission closed at the high watermark");

		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);

		// ---- Property 1: reclamation can remain blocked while a program is
		// outstanding. The overwrite of LPA 0 invalidates it synchronously
		// (at allocation) and its own admission-time hysteresis check scans
		// for a victim -- the only full, non-frontier candidate (block 6) is
		// still blocked by the held-back last fill's own
		// Ongoing_user_program_count, so no victim is found and the flag
		// records exactly why. --------------------------------------------
		NVMTransactionFlashWR* trigger = makeWrite(0);
		rig.submitOnly(trigger, plane0);
		check(pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 1: reclamation is recorded as blocked by an outstanding program, not silently "
			"abandoned");
		check(rig.stats.Total_foldback_victims == 0,
			"property 1: no victim was selected yet -- the block really is still blocked");

		// ---- Properties 2 and 3: the final relevant completion (the held-
		// back last fill's own program finishing) causes another check, and
		// that check alone -- with no further host write in between --
		// starts the episode. ------------------------------------------------
		const unsigned long victims_before = rig.stats.Total_foldback_victims;
		rig.drainOneCompletion();
		check(rig.stats.Total_foldback_victims == victims_before + 1,
			"property 2: the final relevant completion caused another check, which selected exactly "
			"one new victim");
		check(!pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 2: the flag is cleared once the recheck it was waiting for has run");
		for (unsigned int i = 1; i < effective_cap; i++) {
			check(rig.amu.isLpaLockedForGc(0, 0 + i),
				"property 3: LPA " + std::to_string(0 + i) + " is locked by an episode that started "
				"from a completion alone -- no second host write was issued between the trigger "
				"overwrite and this point");
		}

		// ---- Property 4: repeated completions (the episode's own migration
		// reads, destination writes, and erase) cannot schedule the same
		// victim a second time -- the flag stays false and the victim count
		// stays at exactly one throughout the rest of this episode's own
		// lifetime. ------------------------------------------------------------
		const unsigned long victims_after_selection = rig.stats.Total_foldback_victims;
		rig.drain();  // runs every remaining completion for this episode to the end
		check(rig.stats.Total_foldback_victims == victims_after_selection,
			"property 4: none of the episode's own later completions (reads, destination writes, "
			"erase) re-triggered victim selection a second time",
			"victims after selection=" + std::to_string(victims_after_selection)
				+ " victims at end=" + std::to_string(rig.stats.Total_foldback_victims));
		check(rig.stats.Total_pslc_blocks_reclaimed == 1 && rig.stats.Total_pslc_erase_count == 1,
			"property 4: exactly one block was ever reclaimed for this episode");
	}

	// =======================================================================
	// Property 5: no recheck when a recheck is not required. An ordinary
	// write under low occupancy (admission still open, nothing blocked)
	// must never set the flag across its own completion.
	// =======================================================================
	{
		Rig rig("ct5", /*foldbackReserveBlocksPerPlane*/ 2);
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);

		check(!pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 5 setup: flag starts false on an idle, newly built rig");
		NVMTransactionFlashWR* ordinary = makeWrite(0);
		rig.submitOnly(ordinary, plane0);
		check(!pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 5: an ordinary write under low occupancy never sets the flag at issuance");
		rig.drainOneCompletion();
		check(!pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 5: the flag stays false across that write's own completion -- no recheck was "
			"required, so none ran");
		check(rig.stats.Total_foldback_victims == 0,
			"property 5: no victim was selected -- there was nothing to reclaim");
		rig.drain();
	}

	// =======================================================================
	// Property 6: an overwrite issued BEFORE the migration reacts (while the
	// filling write it overwrites is still outstanding) invalidates the old
	// slot synchronously, at allocation -- independent of either write's own
	// program completion. This is the exact mechanism properties 1-4 above
	// rely on, pinned here directly and in isolation.
	// =======================================================================
	{
		Rig rig("ct6", /*foldbackReserveBlocksPerPlane*/ 2);
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);

		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		NVMTransactionFlashWR* last_fill = makeWrite(0 + effective_cap - 1);
		rig.submitOnly(last_fill, plane0);  // outstanding: its own completion has not run

		check(pbke->Blocks[6].Invalid_page_count == 0,
			"property 6 setup: before the overwrite, nothing in the victim block is invalid yet");
		NVMTransactionFlashWR* overwrite = makeWrite(0);
		rig.submitOnly(overwrite, plane0);  // also outstanding -- neither write has completed
		check(pbke->Blocks[6].Invalid_page_count == 1,
			"property 6: the overwrite invalidated LPA 0's old slot synchronously, at allocation -- "
			"before either its own program or the held-back last fill's program has completed");
		rig.drain();
	}

	// =======================================================================
	// Property 7: an overwrite issued DURING migration (after the
	// completion-triggered episode has locked its LPAs, before it finishes)
	// obeys the same LPA barrier an ordinary, write-triggered episode
	// already enforces -- it is parked, not dispatched, and replays once
	// the barrier releases.
	// =======================================================================
	{
		Rig rig("ct7", /*foldbackReserveBlocksPerPlane*/ 2, /*max_ongoing_gc_reqs_per_plane*/ 1);

		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		rig.submitOnly(makeWrite(0 + effective_cap - 1), plane0);
		NVMTransactionFlashWR* trigger = makeWrite(0);
		rig.submitOnly(trigger, plane0);
		rig.drainOneCompletion();  // completion-triggered recheck locks the episode
		check(rig.amu.isLpaLockedForGc(0, 2), "property 7 setup: LPA 2 is locked by the triggered episode");

		NVMTransactionFlashWR* overwrite_behind_lock = makeWrite(2);
		rig.submitThroughBarrierCheck(overwrite_behind_lock, plane0);
		check(!overwrite_behind_lock->physicalAddressDetermined,
			"property 7: the overwrite behind the lock is parked, not dispatched, during a "
			"completion-triggered episode");
		const PPA_type ppa_before_replay = rig.amu.mappedPpa(2);
		rig.drain();
		check(!rig.amu.isLpaLockedForGc(0, 2), "property 7: LPA 2 is unlocked once the episode completes");
		check(rig.amu.mappedPpa(2) != NO_PPA && rig.amu.mappedPpa(2) != ppa_before_replay,
			"property 7: the parked overwrite replayed once the barrier released, past the "
			"migration's own copy");
	}

	// =======================================================================
	// Property 8: a block reclaimed by a completion-triggered episode
	// returns to the free pool, freshly erased, Mode still pSLC -- not lost,
	// not left in limbo.
	// =======================================================================
	{
		Rig rig("ct8", /*foldbackReserveBlocksPerPlane*/ 2);
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);

		const size_t free_pool_before = pbke->PSLC_Free_block_pool.size();
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		rig.submitOnly(makeWrite(0 + effective_cap - 1), plane0);
		rig.submitOnly(makeWrite(0), plane0);
		rig.drainOneCompletion();  // completion-triggered recheck selects and locks block 6
		rig.drain();  // run the episode (reads, writes, erase) to completion

		check(rig.stats.Total_pslc_blocks_reclaimed == 1, "property 8 setup: exactly one block was reclaimed");
		bool found_fresh = false;
		for (const auto& entry : pbke->PSLC_Free_block_pool) {
			if (entry.second->BlockID == 6 && entry.second->Current_page_write_index == 0
				&& entry.second->Mode == BlockDensityMode::PSLC) {
				found_fresh = true;
			}
		}
		check(found_fresh,
			"property 8: the reclaimed block is back in PSLC_Free_block_pool, freshly erased, Mode "
			"still pSLC",
			"free pool size before=" + std::to_string(free_pool_before)
				+ " after=" + std::to_string(pbke->PSLC_Free_block_pool.size()));
	}

	// =======================================================================
	// Property 9 (FDP): a completion-triggered episode preserves the
	// migrated destination's RUH identity (reclaimGroupId/reclaimUnitId)
	// against the source pSLC block's own, exactly as
	// test_fdp_pslc_foldback_migration.cpp's Part A already proves for the
	// write-triggered path -- pinned here specifically for the completion-
	// triggered path.
	// =======================================================================
	{
		const unsigned int kFdpBlocks = 128;  // FDP's own native frontier setup needs headroom.
		const unsigned int kFdpReservationPercent = 1, kFdpForeignReserve = 2;
		DeviceStats& stats = newDeviceStats();
		const sim_time_type kNativeRead[4] = { 1000, 1000, 1000, 1000 };
		const sim_time_type kNativeProgram[4] = { 2000, 2000, 2000, 2000 };
		FlashChip chip("ct9.chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kFdpBlocks, kPages,
			const_cast<sim_time_type*>(kNativeRead), 8000, const_cast<sim_time_type*>(kNativeProgram),
			300000, 100, 100, 20, 0, 0, 500, 1000, 40000);
		Simulator->AddObject(&chip);
		FlashChip** chips = new FlashChip*[1]{ &chip };
		// channel is a leaked raw pointer, never destructed -- matching the
		// Rig struct's own proven-safe pattern above (its `channel` member
		// is also `ONFIChannelNVDDR2*`, constructed via `new`, intentionally
		// never deleted). A stack VALUE here would run ONFIChannelNVDDR2's
		// real destructor at scope exit, which this harness does not expect
		// to survive (confirmed: this was the actual cause of a signal 6
		// abort immediately after this block's own checks, before Section
		// 10 ever ran).
		ONFIChannelNVDDR2* channel = new ONFIChannelNVDDR2(0, 1, chips, 1);
		ONFIChannelBase** channels = new ONFIChannelBase*[1]{ channel };
		NVMPHYONFINVDDR2 controller("ct9.controller", channels, 1, 1, kDies, kPlanes, stats);
		Simulator->AddObject(&controller);
		FlashBlockManagerFDP bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kFdpBlocks, kPages, RUHIsolationModes::PERSISTENTLY_ISOLATED, Flash_Technology_Type::QLC,
			/*pslc_enabled*/ true, kFdpReservationPercent, kFoldHighWatermark, kFoldLowWatermark,
			kFdpForeignReserve);
		FTL ftl("ct9.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kFdpBlocks, kPages,
			kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats);
		TSUPriorityOutOfOrder tsu("ct9.tsu", &ftl, &controller, Flash_Technology_Type::QLC,
			kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, false);
		Simulator->AddObject(&tsu);
		AmuProbe amu("ct9", &ftl, &bm, &controller, kFdpReservationPercent, /*fdp_enabled*/ true, kFdpBlocks);
		Simulator->AddObject(&amu);
		GCAndWLUnitPageLevel gc("ct9.gc", &amu, &bm, &tsu, &controller,
			GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
			kChannels, kChips, kDies, kPlanes, kFdpBlocks, kPages, kSectorsPerPage,
			false, 0.0, stats, 4, false, false, 100000, 1);
		Simulator->AddObject(&gc);
		bm.SetGCAndWLUnit(&gc);
		ftl.BlockManager = &bm; ftl.TSU = &tsu; ftl.Address_Mapping_Unit = &amu; ftl.GC_and_WL_Unit = &gc;
		Simulator->StartSimulation();

		const uint16_t ruh = 5;
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			NVMTransactionFlashWR* w = makeWrite(100 + i, ruh);
			w->address = plane0;
			amu.allocatePageInPlaneForUserWrite(w, false);
			tsu.PrepareForTransactionSubmit();
			tsu.SubmitTransaction(w);
			tsu.Schedule();
			Simulator->StartSimulation();
		}
		NVMTransactionFlashWR* last_fill = makeWrite(100 + effective_cap - 1, ruh);
		last_fill->address = plane0;
		amu.allocatePageInPlaneForUserWrite(last_fill, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(last_fill);
		tsu.Schedule();  // held outstanding -- not drained

		PlaneBookKeepingType* pbke = bm.GetPlaneBookkeepingEntry(plane0);
		flash_block_ID_type source_block_id = 0;
		bool found_source = false;
		for (unsigned int bid = 0; bid < kFdpBlocks; bid++) {
			if (pbke->Blocks[bid].Mode == BlockDensityMode::PSLC
				&& pbke->Blocks[bid].reclaimUnitId == ruh
				&& pbke->Blocks[bid].Current_page_write_index == effective_cap) {
				source_block_id = bid; found_source = true;
				break;
			}
		}
		check(found_source, "property 9: the RUH's full pSLC source block is identifiable before the "
			"completion-triggered recheck runs");
		if (!found_source) {
			Simulator->RemoveObject(&chip);
			Simulator->RemoveObject(&controller);
			Simulator->RemoveObject(&tsu);
			Simulator->RemoveObject(&amu);
			Simulator->RemoveObject(&gc);
			std::cout << "RESULT: FAIL" << std::endl;
			return 1;
		}
		const uint16_t source_rgi = pbke->Blocks[source_block_id].reclaimGroupId;
		const uint16_t source_ruh = pbke->Blocks[source_block_id].reclaimUnitId;

		// The overwrite synchronously invalidates LPA 100; the flag now
		// records the block as blocked by the held-back last fill's own
		// outstanding program (same mechanism as properties 1-4 above).
		NVMTransactionFlashWR* overwrite = makeWrite(100, ruh);
		overwrite->address = plane0;
		amu.AssignPpaAndDispatch({ (SSD_Components::NVMTransaction*)overwrite });
		check(pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 9: the RUH's source block is recorded as blocked by an outstanding program");

		bool stopRequested = true;
		struct Local {
			static void stopOnNext(void* ctx, SSD_Components::NVMTransactionFlash*) {
				bool* flag = static_cast<bool*>(ctx);
				if (*flag) { Simulator->StopSimulation(); *flag = false; }
			}
		};
		controller.ConnectToTransactionServicedSignal(&Local::stopOnNext, &stopRequested);
		Simulator->StartSimulation();  // drains exactly the held-back last fill's completion
		Simulator->ResumeSimulation();

		check(!pbke->PslcFoldbackAwaitingProgramCompletion,
			"property 9: the completion-triggered recheck ran and cleared the flag");
		check(stats.Total_foldback_victims == 1,
			"property 9: the completion-triggered recheck selected exactly one victim, with no new "
			"host write issued after the overwrite above");

		Simulator->StartSimulation();  // run the migration (reads, writes, erase) to completion

		for (unsigned int i = 1; i < effective_cap; i++) {
			PPA_type ppa = amu.mappedPpa(100 + i);
			check(ppa != NO_PPA, "property 9: LPA " + std::to_string(100 + i) + " still has a valid mapping");
			PhysicalPageAddress addr;
			amu.ppaToAddress(ppa, addr);
			check(pbke->Blocks[addr.BlockID].reclaimGroupId == source_rgi
					&& pbke->Blocks[addr.BlockID].reclaimUnitId == source_ruh,
				"property 9: LPA " + std::to_string(100 + i) + "'s migrated destination carries the "
				"SOURCE block's own, unchanged RUH identity");
		}
		check(stats.Total_pslc_blocks_reclaimed == 1 && stats.Total_pslc_erase_count == 1,
			"property 9: exactly one pSLC block was reclaimed by this completion-triggered episode");

		Simulator->RemoveObject(&chip);
		Simulator->RemoveObject(&controller);
		Simulator->RemoveObject(&tsu);
		Simulator->RemoveObject(&amu);
		Simulator->RemoveObject(&gc);
	}

	// =======================================================================
	// Property 10: no test helper submits a transaction more than once, even
	// while a completion-triggered episode is concurrently in flight for a
	// DIFFERENT, unrelated LPA. (submitThroughBarrierCheck's own unblocked
	// path -- see test_pslc_foldback_adversarial.cpp Section 11 for the
	// original regression this generalizes to the completion-triggered
	// case specifically.)
	// =======================================================================
	{
		Rig rig("ct10", /*foldbackReserveBlocksPerPlane*/ 2, /*max_ongoing_gc_reqs_per_plane*/ 1);

		// Episode A: fill, trigger and drain a FIRST episode to full
		// completion (same shape as properties 1-4's own setup, but fully
		// drained, like Section 1 of test_pslc_foldback_adversarial.cpp) --
		// this leaves LPA 0 with a plain, valid, UNLOCKED native mapping
		// once the episode releases its locks. Using an already-resolved
		// LPA from a fully-finished, disjoint episode (rather than a fresh
		// write issued WHILE episode B below is held outstanding) avoids
		// disturbing episode B's own fill/admission bookkeeping -- a write
		// issued between episode B's hold-back and its drain would run a
		// FULL drain of its own, which would also complete episode B's
		// held-back write prematurely.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(0 + i), plane0);
		}
		rig.submitOnly(makeWrite(0 + effective_cap - 1), plane0);
		rig.submitOnly(makeWrite(0), plane0);  // trigger: invalidates LPA 0, re-mapping it to native
		rig.drain();  // run episode A fully to completion
		check(rig.stats.Total_foldback_victims == 1, "property 10 setup: episode A completed");
		check(!rig.amu.isLpaLockedForGc(0, 0), "property 10 setup: LPA 0 is unlocked once episode A finished");
		const PPA_type ppa_before = rig.amu.mappedPpa(0);

		// Episode B: a FRESH, disjoint LPA window, held outstanding and
		// triggered the same way properties 1-4 use -- its own completion
		// locks ITS siblings only, leaving episode A's already-resolved
		// LPA 0 untouched.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(20 + i), plane0);
		}
		rig.submitOnly(makeWrite(20 + effective_cap - 1), plane0);
		rig.submitOnly(makeWrite(20), plane0);
		rig.drainOneCompletion();  // completion-triggered recheck locks episode B's own LPAs
		check(rig.amu.isLpaLockedForGc(0, 22), "property 10 setup: episode B's own LPAs are locked");
		check(!rig.amu.isLpaLockedForGc(0, 0), "property 10 setup: LPA 0 is unaffected by episode B");

		NVMTransactionFlashWR* unrelated = makeWrite(0);
		rig.submitThroughBarrierCheck(unrelated, plane0);
		check(unrelated->physicalAddressDetermined,
			"property 10: the unrelated, unlocked overwrite dispatches immediately -- the "
			"concurrently in-flight episode does not block it");
		// Reaching this line at all is most of the proof -- the historical
		// bug this generalizes crashed QueueProbe::EnqueueRequest
		// synchronously, during the call above, with "The same object was
		// inserted into a queue more than once."
		rig.drain();
		check(rig.amu.mappedPpa(0) != NO_PPA && rig.amu.mappedPpa(0) != ppa_before,
			"property 10: the unrelated overwrite completed exactly once and moved the mapping, "
			"undisturbed by the concurrently-running completion-triggered episode");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
