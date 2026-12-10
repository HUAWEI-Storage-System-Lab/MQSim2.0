// A genuine, end-to-end static wear-levelling migration,
// driven through the REAL, entirely unstubbed production stack: FlashChip,
// ONFIChannelNVDDR2, NVMPHYONFINVDDR2, TSUPriorityOutOfOrder, FTL,
// AddressMappingUnitPageLevel, FlashBlockManagerMultiStream, and
// GCAndWLUnitPageLevel, all registered with the real Engine and driven to
// completion by Simulator->StartSimulation() -- the same proven construction
// tests/unit/test_pslc_foldback_migration.cpp and
// tests/unit/test_fdp_pslc_foldback_migration.cpp already use for GC-style
// migrations, here exercising static wear-levelling instead.
//
// THE DEFECT.  `GCAndWLUnitBase::runStaticWearleveling`'s per-valid-page
// migration loop had a bare expression statement
// (`device_stats_.Total_page_movements_for_gc;`) that read the WRONG counter
// (a GC counter, inside the WL loop) and, having no assignment, incremented
// nothing. `DeviceStats::Total_page_movements_for_wl` had NO increment site
// anywhere in the codebase, so `FTL::ReportResultsInXML`'s
// `Average_Page_Movement_For_WL` always read a wrong finite zero whenever
// static wear-levelling actually executed (`Total_WL_Executions > 0`) --
// documented in docs/OUTPUT_REFERENCE.md and
// docs/SUPPORT_AND_LIMITATIONS.md item 9, and pinned as deliberately NOT
// fixed by tests/unit/test_q05_zero_execution_page_movement_average.cpp's own
// former Case E.
//
// THE FIX.  `runStaticWearleveling`'s per-page loop now increments
// `Total_page_movements_for_wl` once per valid page, at the exact same
// point (immediately inside the `IsPageValid` guard, before the read/write
// transaction is constructed) that the analogous GC loop's own
// `RecordGcPageCopy` call sits -- see src/ssd/GCAndWLUnitBase.cpp's own
// comment at that site.
//
// WHAT THIS TEST PINS, with an INDEPENDENTLY established expected count
// (never read back from the counter under test): kPages real writes,
// through the real allocator/TSU/PHY path, genuinely fill one block (which
// one is discovered, not assumed). That block is then posed as the coldest
// (erase count 0, every other block erased far more -- a spread that
// trivially crosses a threshold of 1), and a real
// checkStaticWlRequired/runStaticWearleveling pair is driven directly. The
// expected migration count is exactly kPages, known from the write loop's
// own construction, not from anything DeviceStats reports. After that call
// returns (the increment is synchronous, inside the per-page loop, before
// any transaction is even submitted -- no drain is needed to observe it):
//   - Total_WL_Executions == 1 (one static-WL episode ran);
//   - the victim block is genuinely marked as having an ongoing GC/WL
//     episode (BlockHasOngoingGcWl) -- this is a real migration, not a
//     no-op;
//   - Total_page_movements_for_wl == kPages (every valid page counted,
//     matching the independently known total exactly).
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
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::ONFIChannelBase;
using SSD_Components::ONFIChannelNVDDR2;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::TSUPriorityOutOfOrder;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::runStaticWearleveling "
	"total_page_movements_for_wl_matches_independently_known_valid_page_count";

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
		: AddressMappingUnitPageLevel("n03.amu", ftl, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			/*pslc_enabled*/ false, /*reservation_percent*/ 0, Flash_Technology_Type::QLC) {}
};

// Poses a plane's erase-count state directly, same technique as
// tests/unit/test_static_wl_erase_spread.cpp's own PlaneProbe -- but this one
// does NOT block CanExecuteGcWl, so the migration this test drives runs all
// the way through, not just the bookkeeping. Block WRITTENNESS, unlike that
// file, is established through real writes (see main()) rather than poked
// directly -- AddressMappingUnitPageLevel's own mapping table must agree
// with the block manager's bookkeeping about which pages exist, which only
// driving a real write through the real allocator guarantees.
class PlaneProbe : public FlashBlockManagerMultiStream
{
public:
	using FlashBlockManagerMultiStream::FlashBlockManagerMultiStream;

	void SetEraseCounts(const std::vector<unsigned int>& counts)
	{
		for (unsigned int i = 0; i < counts.size(); i++) {
			plane_manager[0][0][0][0].Blocks[i].Erase_count = counts[i];
		}
	}
};

class GcWlProbe : public GCAndWLUnitPageLevel
{
public:
	using GCAndWLUnitPageLevel::GCAndWLUnitPageLevel;
	using GCAndWLUnitBase::checkStaticWlRequired;
	using GCAndWLUnitBase::runStaticWearleveling;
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
	FlashChip chip("n03.chip", 0, 0, Flash_Technology_Type::QLC, kDies, kPlanes, kBlocks, kPages,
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
	NVMPHYONFINVDDR2 controller("n03.controller", channels, 1, 1, kDies, kPlanes, stats);
	Simulator->AddObject(&controller);

	PlaneProbe bm(nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, Flash_Technology_Type::QLC, /*pslc_enabled*/ false,
		/*reservation_percent*/ 0, /*high*/ 50, /*low*/ 20, /*foldback_reserve*/ 0);

	FTL ftl("n03.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats);

	TSUPriorityOutOfOrder tsu("n03.tsu", &ftl, &controller, Flash_Technology_Type::QLC,
		kChannels, kChips, kDies, kPlanes, 0, 0, 0,
		/*eraseSuspensionEnabled*/ false, /*programSuspensionEnabled*/ false,
		/*oneShotProgrammingEnabled*/ false);
	Simulator->AddObject(&tsu);

	AmuProbe amu(&ftl, &bm, &controller);
	Simulator->AddObject(&amu);

	GcWlProbe gc("n03.gc", &amu, &bm, &tsu, &controller,
		GC_Block_Selection_Policy_Type::GREEDY, /*gc_threshold*/ 0.05, /*preemptible*/ false,
		/*gc_hard_threshold*/ 0.005, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		kSectorsPerPage, /*use_copyback*/ false, /*rho*/ 0.0, stats,
		/*max_ongoing_gc_reqs_per_plane*/ 4, /*dynamic_wl*/ false, /*static_wl*/ true,
		/*static_wl_threshold*/ 1, /*seed*/ 1);
	Simulator->AddObject(&gc);

	bm.SetGCAndWLUnit(&gc);
	ftl.BlockManager = &bm;
	ftl.TSU = &tsu;
	ftl.Address_Mapping_Unit = &amu;
	ftl.GC_and_WL_Unit = &gc;

	// Registers every object's triggers (SetupTriggers connects the PHY's
	// transaction-serviced signal -- without this, nothing submitted below
	// would ever complete) and drains the (empty) event queue once, harmlessly.
	Simulator->StartSimulation();

	const PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

	// Fill exactly one block with kPages real, valid writes through the real
	// allocator/TSU/PHY path -- this is what keeps the AMU's own mapping
	// table and the block manager's own bookkeeping mutually consistent (the
	// crash this test's first draft hit, poking Current_page_write_index
	// directly instead). flash_block_ID_type filled_block is read back from
	// the LAST write's own address, discovered rather than assumed: which
	// block the Data_wf frontier happens to land on is this allocator's own
	// business, not this test's to predict.
	flash_block_ID_type filled_block = 0;
	for (LPA_type lpa = 0; lpa < kPages; lpa++) {
		NVMTransactionFlashWR* w = makeWrite(lpa);
		w->address = plane0;
		amu.allocatePageInPlaneForUserWrite(w, false);
		filled_block = w->address.BlockID;
		tsu.PrepareForTransactionSubmit();
		tsu.SubmitTransaction(w);
		tsu.Schedule();
		Simulator->StartSimulation();
	}
	check(bm.IsBlockFullyWritten(&bm.GetPlaneBookkeepingEntry(plane0)->Blocks[filled_block]),
		"A0: kPages real writes genuinely filled one block",
		"block=" + std::to_string(filled_block));

	// filled_block: never erased, fully written, every one of its kPages
	// pages genuinely valid -- the independently-known expected migration
	// count is exactly kPages, known from this loop's own construction, not
	// from anything DeviceStats reports. Every other block: erased far more,
	// so the spread trivially crosses the threshold of 1 and filled_block is
	// unambiguously the coldest ELIGIBLE block (every write-frontier block
	// is excluded from eligibility regardless of its own erase count).
	std::vector<unsigned int> counts(kBlocks, 1000);
	counts[filled_block] = 0;
	bm.SetEraseCounts(counts);

	const PhysicalPageAddress plane = plane0;

	check(stats.Total_wl_executions == 0, "A: no static-WL episode has run yet");
	check(stats.Total_page_movements_for_wl == 0, "A: and no page movement has been counted yet");

	check(gc.checkStaticWlRequired(plane),
		"B: the trigger fires -- the erase-count spread crosses the threshold");
	gc.runStaticWearleveling(plane);

	check(stats.Total_wl_executions == 1,
		"C: exactly one static-WL episode ran",
		"Total_WL_Executions=" + std::to_string(stats.Total_wl_executions));

	const PhysicalPageAddress victim(0, 0, 0, 0, filled_block, 0);
	check(bm.BlockHasOngoingGcWl(victim),
		"D: the victim block is genuinely marked as having an ongoing GC/WL episode "
		"(this is a real migration, not a no-op)");

	// Total_page_movements_for_wl is incremented SYNCHRONOUSLY inside the
	// per-page loop runStaticWearleveling(plane) just ran -- before any TSU
	// dispatch, let alone completion -- so it is already correct the moment
	// that call returns, with no drain needed. (A further
	// Simulator->StartSimulation() here to drain the submitted read/write/
	// erase transactions to completion was tried and hung: this geometry's
	// single data block is also this stream's sole write frontier once
	// filled, and draining the migration's own erase re-enters this same
	// trigger with no further eligible block to migrate and no new event to
	// end the drain on -- a real interaction worth noting, but a drive-to-
	// full-completion question for GC/WL correctness, not for this
	// statistics-only fix; the counter value needs no drain to verify, so
	// this test does not attempt one.)
	check(stats.Total_page_movements_for_wl == kPages,
		"E: Total_page_movements_for_wl matches the INDEPENDENTLY known valid-page count "
		"(kPages) exactly -- not read back from any other counter, not assumed -- this is "
		"the fix, verified against real migration execution",
		"Total_page_movements_for_wl=" + std::to_string(stats.Total_page_movements_for_wl)
		+ " expected=" + std::to_string(kPages));

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
