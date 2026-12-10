// M2.5 Correctness Closure (TASK 1/2) -- deterministic reproduction of the
// "reclamation stall on non-revisited data" limitation disclosed in
// docs/pslc/M2.5_CHECKPOINT4_REPORT.md, and direct proof that the fix in
// GCAndWLUnitBase::CheckFoldbackRequired resolves it.
//
// ROOT CAUSE (see the function's own comments): the Checkpoint 4 GREEDY scan
// required `candidate.Invalid_page_count > 0` for fold-back eligibility.
// Contract Sec 3.4 makes a page eligible "as soon as it is durably written",
// with NO invalidation requirement; Sec 4.1 uses invalid-page count only as
// GREEDY's ranking/tie-break metric among eligible candidates. Under a
// workload whose written pSLC blocks are never overwritten (an ever-growing,
// never-repeated LPA space -- the "non-revisited data" case), every
// fully-written pSLC block has Invalid_page_count == 0 forever, so the old
// exclusion left GREEDY with no candidate at all, permanently: admission
// would close at the high watermark and never reopen, no matter how long the
// workload continued.
//
// This file issues EXACTLY such a workload -- strictly increasing LPAs, never
// repeated, so nothing in the pSLC pool is ever invalidated by a host
// overwrite -- and proves fold-back still reclaims blocks and admission still
// reopens. It also proves this happens WITHOUT any further host write once
// the triggering write returns (the self-rearming erase-completion trigger
// runs the chain to completion inside that same call), which is simultaneously
// the quiescence liveness property TASK 4 asks for: eligible, already-
// triggered work is not stranded once the host stops.
//
// This is not merely "a correct no-eligible-victim classification" (TASK 1
// explicitly forbids classifying capacity infeasibility as a scheduling
// defect, and this scenario is neither: destination capacity is feasible, and
// a victim genuinely exists under the approved eligibility rule) -- it is a
// direct, executable demonstration that the specific defect identified by
// TASK 1 is fixed by TASK 2's change.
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
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::CheckFoldbackRequired "
	"a_never_revisited_workload_still_reclaims_pslc_and_reopens_admission";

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
const unsigned int kBlocks = 16, kPages = 24, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
const unsigned int kReservationPercent = 25;
const unsigned int kFoldHighWatermark = 50;
const unsigned int kFoldLowWatermark = 10;
const unsigned int kFoldbackReserveBlocksPerPlane = 4;
// Enough never-repeated blocks' worth of writes to cross the high watermark
// several times over if reclamation genuinely keeps pace -- NOT merely once.
const unsigned int kBlockFills = 24;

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
		: AddressMappingUnitPageLevel("nr.amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ true, kReservationPercent, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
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

	const sim_time_type kNativeRead[4] = { 1000, 1000, 1000, 1000 };
	const sim_time_type kNativeProgram[4] = { 2000, 2000, 2000, 2000 };
	FlashChip chip("nr.chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
		const_cast<sim_time_type*>(kNativeRead), /*oneShotProgramLatency*/ 8000, const_cast<sim_time_type*>(kNativeProgram),
		/*eraseLatency*/ 300000, /*suspendProgram*/ 100, /*suspendErase*/ 100,
		/*commProtocolDelayRead*/ 20, /*commProtocolDelayWrite*/ 0, /*commProtocolDelayErase*/ 0,
		/*pslcRead*/ 500, /*pslcProgram*/ 1000, /*pslcErase*/ 40000);
	Simulator->AddObject(&chip);

	FlashChip** chips = new FlashChip*[1]{ &chip };
	ONFIChannelNVDDR2* channel = new ONFIChannelNVDDR2(0, 1, chips, /*ChannelWidth*/ 1);
	ONFIChannelBase** channels = new ONFIChannelBase*[1]{ channel };
	NVMPHYONFINVDDR2 controller("nr.controller", channels, 1, 1, kDies, kPlanes, stats);
	Simulator->AddObject(&controller);

	FlashBlockManagerMultiStream bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent,
		kFoldHighWatermark, kFoldLowWatermark, kFoldbackReserveBlocksPerPlane);

	FTL ftl("nr.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats);

	TSUPriorityOutOfOrder tsu("nr.tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		kChannels, kChips, kDies, kPlanes, 0, 0, 0, false, false, /*oneShot*/ false);
	Simulator->AddObject(&tsu);

	AmuProbe amu(&ftl, &bm, &controller);
	Simulator->AddObject(&amu);

	GCAndWLUnitPageLevel gc("nr.gc", &amu, &bm, &tsu, &controller,
		GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.005,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		false, 0.0, stats, /*max_ongoing_gc_reqs_per_plane*/ 4,
		false, false, 100000, 1);
	Simulator->AddObject(&gc);

	bm.SetGCAndWLUnit(&gc);
	ftl.BlockManager = &bm;
	ftl.TSU = &tsu;
	ftl.Address_Mapping_Unit = &amu;
	ftl.GC_and_WL_Unit = &gc;
	Simulator->StartSimulation();

	const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
	const unsigned int effective_cap = kPages / bits;
	PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);
	PlaneBookKeepingType* pbke = bm.GetPlaneBookkeepingEntry(plane0);

	auto submitWrite = [&](NVMTransactionFlashWR* w) {
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
		Simulator->StartSimulation();
	};

	unsigned int lpa_cursor = 0;

	for (unsigned int fill = 0; fill < kBlockFills; fill++) {
		// Strictly increasing, never-repeated LPAs: nothing already resident
		// in the pSLC pool is ever invalidated by a host overwrite. Any
		// invalidation fold-back later observes can only have come from its
		// OWN migration reads moving a page out, never from this loop.
		for (unsigned int i = 0; i < effective_cap; i++) {
			submitWrite(makeWrite(lpa_cursor++));
		}
	}

	// Admission's own closed/reopened transition is confirmed by
	// Max_pslc_occupancy_percent below (it cannot reach the high watermark
	// without admission having closed at that moment, by construction of
	// CheckFoldbackRequired's own hysteresis latch) -- a direct, separately
	// sampled "is it closed right now" check is not reliable here: the fix
	// reclaims promptly enough (the self-rearming erase-completion trigger)
	// that admission can close and reopen again within the span of writes
	// that make up a single block-fill, so no external sampling point is
	// guaranteed to land inside the closed window.
	check(stats.Max_pslc_occupancy_percent >= kFoldHighWatermark,
		"setup: recorded peak occupancy reached the high watermark",
		"Max_pslc_occupancy_percent=" + std::to_string(stats.Max_pslc_occupancy_percent) + "%");

	// ---- The actual reproduction/fix proof ---------------------------------
	// Under the pre-fix eligibility rule (Invalid_page_count > 0 required),
	// every one of the kBlockFills written blocks has Invalid_page_count == 0
	// (nothing here ever overwrites an existing LPA), so GREEDY would find no
	// candidate, ever: Total_foldback_victims would stay 0 and admission would
	// never reopen, no matter how long this loop ran. The fix makes a
	// zero-invalid, fully-written block eligible, so it must be nonzero here.
	check(stats.Total_foldback_victims > 0,
		"fix proof: fold-back selected at least one victim from an all-valid (zero invalid pages) "
		"pool, despite a workload that never overwrites any LPA already resident in pSLC",
		"Total_foldback_victims=" + std::to_string(stats.Total_foldback_victims));
	check(stats.Total_pslc_blocks_reclaimed > 0,
		"fix proof: at least one pSLC block was actually reclaimed (erased and returned to the "
		"pool) under the never-revisited workload",
		"Total_pslc_blocks_reclaimed=" + std::to_string(stats.Total_pslc_blocks_reclaimed));
	check(bm.PslcAdmissionOpen(plane0, 0),
		"fix proof: admission reopened (occupancy reached the low watermark) with no host "
		"overwrite ever having occurred -- the prior reported stall ('permanent residency in a "
		"bypass-only state when reclamation is feasible') does not reproduce after the fix",
		"occupancy=" + std::to_string(bm.PslcOccupancyPercent(plane0)) + "%");
	check(pbke->FoldbackBlocksReserved == 0,
		"reservation accounting: the ceiling is back to zero once the run quiesces -- no leak "
		"from the extra victim-selection activity this scenario exercises");

	// ---- Quiescence: TASK 4's liveness property, proven here for free ------
	// No further host write is issued below. Every one of the PASS lines
	// above already reflects the FINAL state after the last submitWrite call
	// returned -- the self-rearming erase-completion trigger (added alongside
	// the eligibility fix) ran any further eligible, feasible episodes to
	// completion inside that same call, with no additional host request and
	// no synthesized NAND completion event. If the chain had instead stopped
	// after only the one episode the triggering write itself caused, and
	// occupancy were still above the low watermark with more eligible,
	// feasible victims left unclaimed, the admission-reopened check above
	// would already have failed.
	check(stats.Total_foldback_victims == stats.Total_pslc_blocks_reclaimed
		&& stats.Total_foldback_victims == stats.Total_pslc_erase_count,
		"quiescent chain: every victim this run selected was actually reclaimed and erased -- "
		"no episode left half-finished once host requests stopped",
		"victims=" + std::to_string(stats.Total_foldback_victims)
			+ " reclaimed=" + std::to_string(stats.Total_pslc_blocks_reclaimed)
			+ " erases=" + std::to_string(stats.Total_pslc_erase_count));
	check(stats.Total_gc_executions == 0 && stats.Total_page_movements_for_gc == 0,
		"disjoint domains: native GC's own counters stayed at zero -- the self-rearming trigger "
		"added at erase completion never misfires into native GC's own accounting");

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
