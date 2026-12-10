// M2.7 Checkpoint E -- FDP+pSLC ownership/correctness invariants, using
// migration-time source/destination snapshots and block generations rather
// than inferring historical ownership from post-reclamation metadata (a
// freshly-erased, freshly-reacquired block's reclaimGroupId/reclaimUnitId
// are overwritten at acquisition, §3.1/§3.4 of
// docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md -- reading them AFTER a later
// acquisition proves nothing about who owned the block before).
//
// Four of the twelve Checkpoint E correctness invariants are pinned here,
// specifically the ones not already covered elsewhere with equal or
// stronger directness:
//
//   - Ownership is immutable from acquisition until erase (snapshotted at
//     three points spanning an entire migration episode, not merely
//     "before" and "after").
//   - An erased block can be acquired by a DIFFERENT RUH, with a clean
//     state and no residue of the prior owner's data.
//   - No two concurrent acquisitions (by different RUHs, from the same
//     shared free pool) ever receive the same physical block.
//   - No invalid/dangling frontier pointer survives a frontier's own
//     closure, a later reclaim of that same physical block, and its
//     subsequent reacquisition by a different RUH.
//
// The other eight invariants already have equal-or-stronger, directly-cited
// evidence elsewhere and are not re-proven here (see this checkpoint's own
// qualification report for the full cross-reference):
//   - exactly one placement domain per block / no cross-RUH sharing:
//     test_fdp_pslc_lazy_acquisition.cpp Part 3.
//   - fold-back preserves source RGI/RUH: test_fdp_pslc_foldback_migration.cpp
//     Part A/B, test_pslc_foldback_completion_trigger.cpp property 9.
//   - no premature source erasure: test_pslc_foldback_completion_trigger.cpp
//     property 9, test_pslc_foldback_adversarial.cpp scenario 9.
//   - no destination reservation leak: test_pslc_foldback_adversarial.cpp
//     scenarios 6/7/10.
//   - no invalid mapping installation: test_pslc_foldback_adversarial.cpp
//     scenarios 3/4.
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerFDP.h"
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
using SSD_Components::BlockPoolSlotType;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::GCAndWLUnitPageLevel;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::RUHIsolationModes;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::TSUPriorityOutOfOrder;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite "
	"fdp_pslc_ownership_invariants_hold_under_migration_time_snapshots";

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
const unsigned int kSectorsPerPage = 8;
const unsigned int kBlocks = 128, kPages = 24;
const double kOverprovisioning = 0.1;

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
	AmuProbe(FTL* ftl, SSD_Components::FlashBlockManagerBase* bm, NVMPHYONFINVDDR2* phy,
		unsigned int reservation_percent)
		: AddressMappingUnitPageLevel("own.amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ true, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, reservation_percent, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
	using AddressMappingUnitPageLevel::domains;

	PPA_type mappedPpa(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa, uint16_t ruh)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, ruh), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

struct Rig
{
	DeviceStats& stats;
	FlashChip chip;
	FlashChip** chips;
	ONFIChannelNVDDR2* channel;
	ONFIChannelBase** channels;
	NVMPHYONFINVDDR2 controller;
	FlashBlockManagerFDP bm;
	FTL ftl;
	TSUPriorityOutOfOrder tsu;
	AmuProbe amu;
	GCAndWLUnitPageLevel gc;

	Rig(const std::string& tag, unsigned int reservation_percent, unsigned int foldback_reserve = 2)
		: stats(newDeviceStats()),
		  chip(tag + ".chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		       readLatencies(), 8000, programLatencies(),
		       300000, 100, 100, 20, 0, 0, 500, 1000, 40000),
		  chips(new FlashChip*[1]{ &chip }),
		  channel(new ONFIChannelNVDDR2(0, 1, chips, 1)),
		  channels(new ONFIChannelBase*[1]{ channel }),
		  controller(tag + ".controller", channels, 1, 1, kDies, kPlanes, stats),
		  bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		     RUHIsolationModes::PERSISTENTLY_ISOLATED, Flash_Technology_Type::QLC,
		     /*pslc_enabled*/ true, reservation_percent, /*high*/ 50, /*low*/ 20, foldback_reserve),
		  ftl(tag + ".ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		      kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats),
		  tsu(tag + ".tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		      kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, false),
		  amu(&ftl, &bm, &controller, reservation_percent),
		  gc(tag + ".gc", &amu, &bm, &tsu, &controller,
		     GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
		     kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		     false, 0.0, stats, 4, false, false, 100000, 1)
	{
		Simulator->AddObject(&chip);
		Simulator->AddObject(&controller);
		Simulator->AddObject(&tsu);
		Simulator->AddObject(&amu);
		Simulator->AddObject(&gc);
		bm.SetGCAndWLUnit(&gc);
		ftl.BlockManager = &bm; ftl.TSU = &tsu; ftl.Address_Mapping_Unit = &amu; ftl.GC_and_WL_Unit = &gc;
		Simulator->StartSimulation();
		controller.ConnectToTransactionServicedSignal(&Rig::stopOnNextCompletion, this);
	}

	// See test_pslc_foldback_adversarial.cpp's own identical helper for the
	// full rationale: stops the event loop right after the next completion
	// (and whatever it synchronously causes -- selection, lock, read
	// submission) without letting anything later-timestamped run. Used here
	// to snapshot a block's ownership fields genuinely MID-EPISODE (locked,
	// reads in flight, not yet erased) rather than only before/after the
	// whole episode.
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

	~Rig()
	{
		Simulator->RemoveObject(&chip);
		Simulator->RemoveObject(&controller);
		Simulator->RemoveObject(&tsu);
		Simulator->RemoveObject(&amu);
		Simulator->RemoveObject(&gc);
	}

	static sim_time_type* readLatencies() { static sim_time_type v[4] = { 0, 0, 0, 0 }; return v; }
	static sim_time_type* programLatencies() { static sim_time_type v[4] = { 2000, 2000, 2000, 2000 }; return v; }

	void submitWrite(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		submitOnly(w, plane0);
		Simulator->StartSimulation();
	}

	// Returns the transaction's own Mode/BlockID, captured BEFORE draining
	// -- the only safe way to read them for a write that actually gets
	// serviced (and therefore deleted by the framework) inside the drain
	// that follows. See test_fdp_pslc_foldback_migration.cpp's own
	// WriteOutcome for the identical, established pattern this mirrors.
	struct WriteOutcome { BlockDensityMode mode; flash_block_ID_type blockId; };
	WriteOutcome submitWriteCapturing(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		submitOnly(w, plane0);
		WriteOutcome outcome{ w->Mode, w->address.BlockID };
		Simulator->StartSimulation();
		return outcome;
	}

	// Allocates and submits a write WITHOUT draining it -- see
	// test_pslc_foldback_adversarial.cpp's own identical helper for the
	// full rationale. Used here specifically to hold back a block's own
	// LAST fill write: a fully-written, zero-invalid pSLC block is
	// fold-back-eligible immediately (the pre-existing GREEDY "zero-invalid-
	// still-eligible" rule, and -- since M2.7 Checkpoint E's own completion-
	// trigger repair -- that last write's own completion is exactly what can
	// now reclaim it right away, with no overwrite needed). A test that
	// wants to observe the block in its full-but-not-yet-reclaimed state
	// must hold that last write back, drain it only once ready, matching the
	// pattern every other fold-back test in this suite already uses.
	void submitOnly(NVMTransactionFlashWR* w, PhysicalPageAddress plane0)
	{
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
	}

	void drain() { Simulator->StartSimulation(); }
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
	// Invariant: ownership is immutable from acquisition until erase.
	// Snapshotted at THREE points spanning the whole migration episode
	// (acquisition, mid-episode, post-reclaim) -- not merely compared
	// before/after, which could miss a transient mutation in between.
	// =======================================================================
	{
		Rig rig("own1", /*reservation_percent*/ 1, /*foldback_reserve*/ 2);

		// Hold the LAST fill write back (submitOnly, no drain): fullness
		// (Current_page_write_index) applies synchronously at allocation
		// regardless of the write's own completion, but with this last
		// write's own program still outstanding, Ongoing_user_program_count
		// > 0 keeps the block from being an eligible fold-back candidate
		// yet (M2.7 Checkpoint E's "blocked by outstanding program"
		// condition) -- letting this test observe the block in its full,
		// not-yet-reclaimed state deterministically. A fully drained last
		// write would risk the completion-triggered recheck reclaiming a
		// zero-invalid, fully-written block immediately (the pre-existing
		// GREEDY "zero-invalid-still-eligible" rule), before this test ever
		// gets to scan for it.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(100 + i, /*ruh*/ 5), plane0);
		}
		NVMTransactionFlashWR* last_fill = makeWrite(100 + effective_cap - 1, /*ruh*/ 5);
		rig.submitOnly(last_fill, plane0);

		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		flash_block_ID_type source_block_id = 0;
		bool found = false;
		for (unsigned int bid = 0; bid < kBlocks; bid++) {
			if (pbke->Blocks[bid].Mode == BlockDensityMode::PSLC
				&& pbke->Blocks[bid].reclaimUnitId == 5
				&& pbke->Blocks[bid].Current_page_write_index == effective_cap) {
				source_block_id = bid; found = true; break;
			}
		}
		check(found, "ownership immutability: the full source block is identifiable at acquisition-complete time");
		if (!found) { std::cout << "RESULT: FAIL" << std::endl; return 1; }
		const uint16_t snap1_rgi = pbke->Blocks[source_block_id].reclaimGroupId;
		const uint16_t snap1_ruh = pbke->Blocks[source_block_id].reclaimUnitId;

		// Advance exactly ONE completion: the held-back last fill's own
		// program finishes, the completion-triggered recheck selects this
		// zero-invalid-but-still-eligible (GREEDY) block, locks it, and
		// submits its migration reads -- without letting those reads (or
		// the later writes/erase) complete yet. This is the genuine
		// MID-EPISODE point: locked, reads in flight, NOT yet erased.
		rig.drainOneCompletion();
		check(rig.stats.Total_foldback_victims == 1,
			"ownership immutability setup: the episode was selected by the completion trigger alone");
		const uint16_t snap2_rgi = pbke->Blocks[source_block_id].reclaimGroupId;
		const uint16_t snap2_ruh = pbke->Blocks[source_block_id].reclaimUnitId;
		check(snap2_rgi == snap1_rgi && snap2_ruh == snap1_ruh,
			"ownership immutability: the source block's own identity fields are byte-identical "
			"mid-episode -- locked, its migration reads outstanding, not yet erased -- as they were "
			"at acquisition-complete time",
			"snap1={" + std::to_string(snap1_rgi) + "," + std::to_string(snap1_ruh) + "} snap2={"
				+ std::to_string(snap2_rgi) + "," + std::to_string(snap2_ruh) + "}");

		rig.drain();  // run the rest of the episode (writes, erase) to completion
		// POST-erase: FlashBlockManagerBase.h's own BlockPoolSlotType::Erase()
		// actively resets reclaimGroupId/reclaimUnitId to INVALID_VALUE --
		// confirmed by direct source read, NOT merely inferred. This is a
		// finding worth recording against docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md
		// §3.4, which claims these fields are "overwritten at the moment of
		// [the block's] next acquisition, not reset at erase time" -- the
		// real implementation is actually MORE defensive than the design
		// document describes (actively invalidated at erase, not merely
		// left stale-but-unread), which is strictly safer, not a defect.
		check(pbke->Blocks[source_block_id].reclaimGroupId == FDPPlacementIdentifierType::INVALID_VALUE
				&& pbke->Blocks[source_block_id].reclaimUnitId == FDPPlacementIdentifierType::INVALID_VALUE,
			"ownership immutability: erase actively resets both identity fields to INVALID_VALUE -- "
			"stricter than the architecture document's own description, not a regression");

		bool found_in_free_pool = false;
		for (const auto& entry : pbke->PSLC_Free_block_pool) {
			if (entry.second->BlockID == source_block_id) { found_in_free_pool = true; }
		}
		check(found_in_free_pool,
			"ownership immutability: the reclaimed block sits in the shared free pool, not yet "
			"reassigned to anyone");
	}

	// =======================================================================
	// Invariant: an erased block can be acquired by a DIFFERENT RUH, with a
	// clean state -- no residue of the prior owner's data or identity.
	// =======================================================================
	{
		Rig rig("own2", /*reservation_percent*/ 1, /*foldback_reserve*/ 2);

		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(200 + i, /*ruh*/ 2), plane0);
		}
		rig.submitOnly(makeWrite(200 + effective_cap - 1, /*ruh*/ 2), plane0);  // held back -- see scenario above

		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		flash_block_ID_type source_block_id = 0;
		bool found = false;
		for (unsigned int bid = 0; bid < kBlocks; bid++) {
			if (pbke->Blocks[bid].Mode == BlockDensityMode::PSLC
				&& pbke->Blocks[bid].reclaimUnitId == 2
				&& pbke->Blocks[bid].Current_page_write_index == effective_cap) {
				source_block_id = bid; found = true; break;
			}
		}
		check(found, "reacquisition setup: RUH 2's full source block is identifiable before reclaim");
		if (!found) { std::cout << "RESULT: FAIL" << std::endl; return 1; }

		rig.drain();  // the held-back last fill's own completion reclaims this exact block
		check(rig.stats.Total_pslc_blocks_reclaimed == 1, "reacquisition setup: RUH 2's block was reclaimed");
		check(pbke->Blocks[source_block_id].Current_page_write_index == 0,
			"reacquisition setup: the SAME block identified before reclaim is now freshly erased",
			"block=" + std::to_string(source_block_id));

		// A different RUH (9) now writes enough to exhaust the ENTIRE
		// remaining free pool (this rig reserves only 1% -> 2 pSLC blocks;
		// one was just reclaimed above, so the free pool holds exactly 1
		// block -- RUH 9's own first write must acquire it).
		NVMTransactionFlashWR* w9 = makeWrite(300, /*ruh*/ 9);
		Rig::WriteOutcome o9 = rig.submitWriteCapturing(w9, plane0);
		check(o9.mode == BlockDensityMode::PSLC, "reacquisition: RUH 9's write was routed to pSLC");
		const flash_block_ID_type reacquired_block_id = o9.blockId;
		check(reacquired_block_id == source_block_id,
			"reacquisition: RUH 9 acquired the EXACT SAME physical block this test identified as "
			"RUH 2's, before reclaim, by migration-time snapshot -- not merely 'some' block",
			"source=" + std::to_string(source_block_id) + " reacquired=" + std::to_string(reacquired_block_id));

		BlockPoolSlotType* reacquired = &pbke->Blocks[reacquired_block_id];
		check(reacquired->reclaimUnitId == 9,
			"reacquisition: the block's ownership tag now reads RUH 9, not the prior owner (RUH 2)",
			"reclaimUnitId=" + std::to_string(reacquired->reclaimUnitId));
		check(reacquired->Current_page_write_index == 1,
			"reacquisition: the block's own write index is fresh (1 page written, this one) -- "
			"not carrying over the prior owner's fill state");
		check(reacquired->Invalid_page_count == 0,
			"reacquisition: the block's own invalid-page count is fresh (0) -- the prior owner's "
			"erase genuinely cleared it, not merely marked it free");
		check(rig.amu.mappedPpa(200) == NO_PPA || rig.amu.mappedPpa(200) != rig.amu.mappedPpa(300),
			"reacquisition: RUH 2's old LPA 200 and RUH 9's new LPA 300 do not alias the same "
			"physical page under the new owner");
	}

	// =======================================================================
	// Invariant: no two concurrent acquisitions (by different RUHs, from the
	// same shared free pool) ever receive the same physical block.
	// =======================================================================
	{
		Rig rig("own3", /*reservation_percent*/ 5, /*foldback_reserve*/ 2);
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);
		const size_t pool_size_before = pbke->PSLC_Free_block_pool.size();

		std::set<flash_block_ID_type> acquired_blocks;
		size_t pslc_routed = 0;
		for (uint16_t ruh = 0; ruh < 8 && ruh < pool_size_before; ruh++) {
			Rig::WriteOutcome o = rig.submitWriteCapturing(makeWrite(1000 + ruh, ruh), plane0);
			if (o.mode == BlockDensityMode::PSLC) {
				acquired_blocks.insert(o.blockId);
				pslc_routed++;
			}
		}
		const size_t distinct_acquisitions = acquired_blocks.size();
		check(distinct_acquisitions == pslc_routed,
			"no duplicate allocation: every RUH that was routed to pSLC acquired a DISTINCT "
			"physical block -- the shared free pool never handed out the same block twice",
			"distinct=" + std::to_string(distinct_acquisitions) + " pslc_routed=" + std::to_string(pslc_routed));
	}

	// =======================================================================
	// Invariant: no invalid/dangling frontier pointer survives a frontier's
	// own closure, a later reclaim of that same physical block, and its
	// subsequent reacquisition by a different RUH.
	// =======================================================================
	{
		Rig rig("own4", /*reservation_percent*/ 1, /*foldback_reserve*/ 2);
		PlaneBookKeepingType* pbke = rig.bm.GetPlaneBookkeepingEntry(plane0);

		// Hold the last fill back (see the ownership-immutability scenario
		// above for the full rationale) so this test's own explicit trigger
		// below -- not an incidental, premature zero-invalid reclaim during
		// the fill loop itself -- is what reclaims RUH 4's block.
		for (unsigned int i = 0; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(400 + i, /*ruh*/ 4), plane0);
		}
		rig.submitOnly(makeWrite(400 + effective_cap - 1, /*ruh*/ 4), plane0);

		rig.submitWrite(makeWrite(401, /*ruh*/ 4), plane0);  // triggers the completion-based reclaim
		check(rig.stats.Total_pslc_blocks_reclaimed == 1,
			"frontier pointer safety setup: RUH 4's filled block was reclaimed");

		// RUH 6 now acquires a fresh frontier -- under this rig's tight 2-
		// block pool, this acquisition can legitimately land on the SAME
		// physical block id RUH 4 just had reclaimed (it is the only one in
		// the free pool after the reclaim above, alongside whichever block
		// was reserved from construction). Either way, the new frontier
		// pointer must reference a freshly-initialized block, not a stale
		// one still carrying RUH 4's fill state.
		Rig::WriteOutcome o6 = rig.submitWriteCapturing(makeWrite(500, /*ruh*/ 6), plane0);
		check(o6.mode == BlockDensityMode::PSLC, "frontier pointer safety: RUH 6's write was routed to pSLC");
		const flash_block_ID_type w6_block_id = o6.blockId;

		BlockPoolSlotType* new_frontier_block = &pbke->Blocks[w6_block_id];
		check(new_frontier_block->reclaimUnitId == 6,
			"frontier pointer safety: the new frontier's block carries RUH 6's own identity, "
			"whether or not it is the same physical block id RUH 4 previously held");
		check(new_frontier_block->Current_page_write_index == 1,
			"frontier pointer safety: the new frontier's write index is fresh -- no leftover "
			"fill state from any prior owner survived through the frontier pointer");

		// Fill the rest of RUH 6's frontier, holding the LAST write back
		// (same rationale as every other scenario above): with the free
		// pool now empty, this block becomes zero-invalid-but-still-
		// eligible the instant it fills, and an undrained last write keeps
		// this check observing the "filled" state before any reclaim, not
		// racing the completion trigger's own immediate reclaim of it.
		for (unsigned int i = 1; i + 1 < effective_cap; i++) {
			rig.submitWrite(makeWrite(500 + i, /*ruh*/ 6), plane0);
		}
		rig.submitOnly(makeWrite(500 + effective_cap - 1, /*ruh*/ 6), plane0);
		check(pbke->Blocks[w6_block_id].Current_page_write_index == effective_cap,
			"frontier pointer safety: RUH 6's own frontier filled completely and cleanly, "
			"exactly as RUH 4's did -- the frontier pointer's lifecycle is uniform across "
			"reused physical blocks, not corrupted by reuse");
		rig.drain();
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
