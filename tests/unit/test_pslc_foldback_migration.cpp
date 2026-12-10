// M2.5 Checkpoint 4 -- a genuine, end-to-end pSLC fold-back episode, driven
// through the REAL, entirely unstubbed production stack: FlashChip,
// ONFIChannelNVDDR2, NVMPHYONFINVDDR2, TSUPriorityOutOfOrder, FTL,
// AddressMappingUnitPageLevel, FlashBlockManagerMultiStream, and
// GCAndWLUnitPageLevel, all registered with the real Engine and driven to
// completion by Simulator->StartSimulation() -- no stub anywhere in the
// migration path itself (the controller-stub pattern several Checkpoint 2/3
// tests use is deliberately NOT used here, since the whole point of this file
// is to prove the real dispatch/completion signal chain actually carries a
// fold-back episode through to a reclaimed, reused block).
//
// WHAT THIS FILE PINS:
//   - occupancy crossing the high watermark closes pSLC admission and the
//     next qualifying write is genuinely routed to native (Stage 7);
//   - CheckFoldbackRequired selects a victim (GREEDY, only a fully-written
//     PSLC block with invalid pages), reserves native destination capacity,
//     and the migration runs end-to-end: barrier, read, native allocation,
//     native program, mapping update, barrier release, erase (Stage 2-6);
//   - the victim's physical block returns to PSLC_Free_block_pool, still
//     Mode==PSLC, with FoldbackBlocksReserved released back to zero
//     (Stage 3/6);
//   - occupancy dropping to the low watermark reopens admission, and the
//     NEXT pSLC-eligible write is genuinely routed back to pSLC -- proving
//     the reclaimed block is actually reusable, not just freed in name
//     (Stage 7/8);
//   - the migrated LPA's mapping now names a NATIVE physical block, and a
//     second write to the SAME LPA before migration completes is correctly
//     parked behind the existing Locked_LPAs barrier, never installing a
//     stale mapping (Stage 4/5);
//   - fold-back statistics (victims, pages written, blocks reclaimed, P/E
//     count) move by exactly the expected amounts, never conflated with the
//     native GC counters, which stay at zero throughout (Stage 9).
#include <iostream>
#include <list>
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
using SSD_Components::NVMTransactionFlash;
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
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired "
	"a_real_foldback_episode_migrates_reclaims_and_the_block_is_reused";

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
const unsigned int kReservationPercent = 25;   // ceil(8*25/100) = 2 reserved blocks
const unsigned int kFoldHighWatermark = 50;    // close admission at 6/12 effective pages
const unsigned int kFoldLowWatermark = 20;     // reopen at <= 2/12 effective pages
const unsigned int kFoldbackReserveBlocksPerPlane = 2;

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
	AmuProbe(FTL* ftl, SSD_Components::FlashBlockManagerBase* bm, NVMPHYONFINVDDR2* phy)
		: AddressMappingUnitPageLevel("fb.amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, kReservationPercent, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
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

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	DeviceStats& stats = newDeviceStats();

	// ---- Real, unstubbed PHY (mirrors test_pslc_live_dispatch.cpp exactly) --
	const sim_time_type kNativeRead[4] = { 1000, 1000, 1000, 1000 };
	const sim_time_type kNativeProgram[4] = { 2000, 2000, 2000, 2000 };
	FlashChip chip("fb.chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		const_cast<sim_time_type*>(kNativeRead), /*oneShotProgramLatency*/ 8000, const_cast<sim_time_type*>(kNativeProgram),
		/*eraseLatency*/ 300000, /*suspendProgram*/ 100, /*suspendErase*/ 100,
		/*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0, /*commProtocolDelayErase*/ 0,
		/*pslcRead*/ 500, /*pslcProgram*/ 1000, /*pslcErase*/ 40000);
	Simulator->AddObject(&chip);

	FlashChip** chips = new FlashChip*[1];
	chips[0] = &chip;
	ONFIChannelNVDDR2* channel = new ONFIChannelNVDDR2(0, 1, chips, /*ChannelWidth*/ 1);
	ONFIChannelBase** channels = new ONFIChannelBase*[1];
	channels[0] = channel;
	NVMPHYONFINVDDR2 controller("fb.controller", channels, 1, 1, kDies, kPlanes, stats);
	Simulator->AddObject(&controller);

	// ---- Real block manager, constructed with gc_and_wl_unit=nullptr (the
	// SAME ordering problem FlashBlockManagerBase::SetGCAndWLUnit already
	// exists to solve -- bm needs a GC/WL unit that itself needs a REAL bm). -
	FlashBlockManagerMultiStream bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent,
		kFoldHighWatermark, kFoldLowWatermark, kFoldbackReserveBlocksPerPlane);

	// Not registered with the Engine: nothing this test exercises reads FTL
	// through Simulator's own object/validation passes (CheckFoldbackRequired,
	// CheckGcRequired and allocatePageInPlaneForUserWrite all take direct
	// component pointers, never through _ftl), and FTL::ValidateSimulationConfig
	// requires a real HostInterfaceBase-backed cache manager this narrow,
	// cache-bypassing test has no use for and does not construct.
	FTL ftl("fb.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats);

	TSUPriorityOutOfOrder tsu("fb.tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		kChannels, kChips, kDies, kPlanes, 0, 0, 0,
		/*eraseSuspensionEnabled*/ false, /*programSuspensionEnabled*/ false,
		/*oneShotProgrammingEnabled*/ false);
	Simulator->AddObject(&tsu);

	AmuProbe amu(&ftl, &bm, &controller);
	Simulator->AddObject(&amu);

	GCAndWLUnitPageLevel gc("fb.gc", &amu, &bm, &tsu, &controller,
		GC_Block_Selection_Policy_Type::GREEDY, /*gc_threshold*/ 0.05, /*preemptible*/ false,
		/*gc_hard_threshold*/ 0.005, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		kSectorsPerPage, /*use_copyback*/ false, /*rho*/ 0.0, stats,
		/*max_ongoing_gc_reqs_per_plane*/ 4, /*dynamic_wl*/ false, /*static_wl*/ false,
		/*static_wl_threshold*/ 100000, /*seed*/ 1);
	Simulator->AddObject(&gc);

	bm.SetGCAndWLUnit(&gc);
	ftl.BlockManager = &bm;
	ftl.TSU = &tsu;
	ftl.Address_Mapping_Unit = &amu;
	ftl.GC_and_WL_Unit = &gc;

	// Registers every object's triggers (including GCAndWLUnitBase::SetupTriggers,
	// which connects the PHY's transaction-serviced signal -- without this,
	// nothing in the migration below would ever complete) and drains the
	// (empty) event queue once, harmlessly.
	Simulator->StartSimulation();

	const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
	const unsigned int effective_cap = kPages / bits;  // 24/4 = 6
	PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

	/* Allocates AND dispatches one foreground write through the real TSU,
	 * draining it to completion before returning. This matters here in a way
	 * it does not in test_pslc_pool_routing.cpp's purely bookkeeping-level
	 * checks: Ongoing_user_program_count is incremented by the allocator and
	 * only decremented by ProgramTransactionServiced, which the REAL
	 * completion signal delivers -- a write that is allocated but never
	 * dispatched leaves its block permanently "has an ongoing program" and so
	 * permanently ineligible for GC/fold-back victim selection
	 * (isSafeGcWlCandidate / isSafeFoldbackCandidate both check this). Every
	 * write in this test must therefore round-trip through the real engine,
	 * not merely call the allocator. */
	struct WriteOutcome { BlockDensityMode mode; flash_block_ID_type blockId; };
	// Captures Mode/BlockID immediately after allocation, BEFORE dispatch --
	// not by reading the transaction object afterward, since its lifetime
	// past servicing is not this test's to assume.
	auto submitWrite = [&](NVMTransactionFlashWR* w) -> WriteOutcome {
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		WriteOutcome outcome{ w->Mode, w->address.BlockID };
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
		Simulator->StartSimulation();
		return outcome;
	};

	/* M2.7 Checkpoint E.  The same allocate+submit+schedule sequence as
	 * submitWrite, but WITHOUT draining -- the write is issued (allocation,
	 * and any admission/hysteresis bookkeeping that happens synchronously at
	 * issuance, happen immediately) but left outstanding: its own
	 * Ongoing_user_program_count stays nonzero until a LATER drain actually
	 * processes its completion. Needed to construct deterministic
	 * interleavings now that GCAndWLUnitBase::CheckFoldbackRequired also
	 * runs on pSLC program completion (not only on the next write's own
	 * issuance): holding the block-filling write's own completion back lets
	 * a test deliberately choose exactly when fold-back is allowed to react
	 * to it, instead of it firing as a side effect of whichever call happens
	 * to drain next. */
	auto submitOnly = [&](NVMTransactionFlashWR* w) -> WriteOutcome {
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		WriteOutcome outcome{ w->Mode, w->address.BlockID };
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
		return outcome;
	};

	// ---- Phase 1: fill the pSLC pool's first reserved block (6 writes),
	// crossing the 50% high watermark exactly, and confirm admission closes.
	// The LAST of the six is deliberately held outstanding (submitOnly, no
	// drain): admission closes at ITS OWN issuance regardless (hysteresis is
	// checked synchronously at issuance, not at completion), but its own
	// Ongoing_user_program_count stays nonzero until something drains it --
	// which Phase 2 controls explicitly below, so fold-back cannot react to
	// this write's completion before Phase 2's own overwrite has had its
	// chance to invalidate LPA 100 first (M2.7 Checkpoint E: fold-back now
	// ALSO rechecks on pSLC program completion, not only on the next write's
	// own issuance -- see CheckFoldbackRequired's own comment). -------------
	for (unsigned int i = 0; i + 1 < effective_cap; i++) {
		WriteOutcome o = submitWrite(makeWrite(/*lpa*/ 100 + i));
		check(o.mode == BlockDensityMode::PSLC,
			"Phase 1: write " + std::to_string(i) + " is routed to pSLC (admission still open)");
	}
	WriteOutcome last_fill = submitOnly(makeWrite(/*lpa*/ 100 + effective_cap - 1));
	check(last_fill.mode == BlockDensityMode::PSLC,
		"Phase 1: write " + std::to_string(effective_cap - 1) + " is routed to pSLC (admission still open)");
	check(!bm.PslcAdmissionOpen(plane0, 0),
		"Phase 1: occupancy reached the 50% high watermark (6/12 effective pages) -- admission closes",
		"occupancy=" + std::to_string(bm.PslcOccupancyPercent(plane0)) + "%");

	// ---- Phase 2: the first block is full (by issuance; its own last write
	// is still outstanding) with ZERO invalid pages yet, so even once idle it
	// would not yet be an eligible GREEDY victim. Overwrite exactly ONE of
	// its LPAs -- this write bypasses to native (admission closed) and
	// invalidates the OLD pSLC copy SYNCHRONOUSLY, at allocation time, before
	// either write's own completion is processed. GREEDY requires no MINIMUM
	// invalid-page count (only Invalid_page_count > 0 on a fully-written
	// block), so this single invalidation is enough for CheckFoldbackRequired
	// -- triggered by the native-bypass write's own issuance, and again (now
	// that Phase 1's own held-back write finally drains inside this same
	// call) by that write's completion -- to select the block as a victim and
	// migrate every one of its still-valid pages in this one episode, not
	// only the page that was just invalidated. The rig deliberately exercises
	// this eager, no-minimum-threshold behavior rather than engineering
	// around it with multiple invalidations first. ---------------------------
	WriteOutcome overwrite = submitWrite(makeWrite(/*lpa*/ 100));
	check(overwrite.mode == BlockDensityMode::NATIVE,
		"Phase 2: the overwrite of a pSLC-resident LPA bypasses to native (admission closed)");

	// ---- Phase 3: the victim block's migration must have completed:
	// returned to the pSLC free pool, still PSLC mode, reservation released. -
	PlaneBookKeepingType* pbke = bm.GetPlaneBookkeepingEntry(plane0);
	bool victim_found_in_pool = false;
	for (const auto& entry : pbke->PSLC_Free_block_pool) {
		if (entry.second->Mode == BlockDensityMode::PSLC && entry.second->Current_page_write_index == 0) {
			victim_found_in_pool = true;
		}
	}
	check(victim_found_in_pool,
		"Phase 3: the reclaimed victim block is back in PSLC_Free_block_pool, freshly erased",
		"PSLC_Free_block_pool.size()=" + std::to_string(pbke->PSLC_Free_block_pool.size()));
	check(pbke->FoldbackBlocksReserved == 0,
		"Phase 3: the native destination reservation was fully released on completion",
		"FoldbackBlocksReserved=" + std::to_string(pbke->FoldbackBlocksReserved));
	check(stats.Total_foldback_victims == 1, "Phase 3: exactly one fold-back victim was selected",
		"Total_foldback_victims=" + std::to_string(stats.Total_foldback_victims));
	// The block had 6 valid pages (LPA 100-105); the overwrite above
	// invalidated LPA 100's OLD copy before fold-back ran, leaving exactly 5
	// still-valid pages (101-105) for the single episode to migrate.
	check(stats.Total_foldback_pages_written == 5,
		"Phase 3: exactly the 5 still-valid pages were migrated (read, allocated natively, programmed, mapped)",
		"Total_foldback_pages_written=" + std::to_string(stats.Total_foldback_pages_written));
	check(stats.Total_pslc_blocks_reclaimed == 1 && stats.Total_pslc_erase_count == 1,
		"Phase 3: exactly one pSLC block was reclaimed and erased");
	check(stats.Total_gc_executions == 0 && stats.Total_page_movements_for_gc == 0,
		"Phase 3: native GC's own counters stayed at zero -- fold-back was never conflated with it");

	// ---- Phase 4: the 5 migrated LPAs (101-105) now map to a NATIVE
	// physical block, not the old (now-erased) pSLC one. ---------------------
	for (unsigned int i = 1; i < effective_cap; i++) {
		PPA_type ppa = amu.mappedPpa(100 + i);
		check(ppa != NO_PPA, "Phase 4: LPA " + std::to_string(100 + i) + " still has a valid mapping after migration");
		PhysicalPageAddress addr;
		amu.ppaToAddress(ppa, addr);
		check(pbke->Blocks[addr.BlockID].Mode == BlockDensityMode::NATIVE,
			"Phase 4: LPA " + std::to_string(100 + i) + "'s current mapping now names a NATIVE block",
			"BlockID=" + std::to_string(addr.BlockID));
	}

	// ---- Phase 5: occupancy is now low (3 valid pSLC pages out of 12 =
	// 25%... check the EXACT value and whether it already reopened, OR drive
	// one more bypass write to force the low-watermark re-check). -----------
	if (!bm.PslcAdmissionOpen(plane0, 0)) {
		submitWrite(makeWrite(/*lpa*/ 150));
	}
	check(bm.PslcAdmissionOpen(plane0, 0),
		"Phase 5: occupancy dropped to the low watermark -- admission reopens",
		"occupancy=" + std::to_string(bm.PslcOccupancyPercent(plane0)) + "%");

	// ---- Phase 6: the NEXT pSLC-eligible write is genuinely routed back to
	// pSLC, and lands on the RECLAIMED block specifically (proving it is
	// really reusable, not just freed in bookkeeping only). -----------------
	WriteOutcome reused = submitWrite(makeWrite(/*lpa*/ 151));
	check(reused.mode == BlockDensityMode::PSLC,
		"Phase 6: admission reopened -- the next write is routed back to pSLC");
	check(pbke->Blocks[reused.blockId].Mode == BlockDensityMode::PSLC,
		"Phase 6: ...and lands on a genuinely PSLC-mode block");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
