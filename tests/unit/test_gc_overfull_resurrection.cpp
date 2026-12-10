// A parked write/read must not be orphaned once its plane's free-block pool
// has already recovered past the routine GC threshold.
//
// A5 GC forward-progress investigation (see
// docs/investigation/a5-gc-forward-progress.md). Phase 5's KvGen 50%/90%
// occupancy fixtures silently lost 3164/9360 and 1576/9360 generated
// requests respectively -- the terminal-state enforcement added earlier in
// this phase (src/main.cpp) was the first thing to ever notice, because
// nothing before it compared generated against serviced counts.
//
// ROOT CAUSE THIS PINS. AddressMappingUnitPageLevel::mangeUnsuccessfulTranslation
// parks a write (or synthetic read) that cannot be placed because its plane
// ran out of free pages, in Write_/Read_transactions_for_overfull_planes. The
// ONLY thing that ever revisits that queue is StartServicingWritesForOverfullPlane,
// called from exactly one place: a GC erase completing on that exact plane.
// Whether GC ever erases that plane again was decided solely by
// GCAndWLUnitPageLevel::CheckGcRequired's `free_block_pool_size <
// block_pool_gc_threshold` gate -- with no knowledge that the plane still had
// a parked transaction. Once ordinary turnover pushed the free pool back
// above that routine threshold, nothing admitted another episode for this
// plane, and the parked transaction had no other resurrection path: this
// test engineers exactly that state (free pool comfortably above threshold,
// one parked write, one genuinely reclaimable block) and checks that GC
// still gets a chance to run.
//
// DIFFERENTIAL. Built against a source tree from before this investigation's
// fixes (`git show feat/a5-phase6-statistics-provenance:src/ssd/...`), this
// test does not pass: free_block_pool_size is deliberately set far above
// block_pool_gc_threshold before the park, so CheckGcRequired's old,
// single-condition gate returns immediately and Total_gc_executions stays at
// 0. This is the defect taking the exact path it should not take, not an
// unrelated failure.
//
// WHAT THIS DOES NOT CLAIM. This investigation's fix is NOT a complete
// repair -- the Phase 5 fixtures above still lose 702/9360 and some smaller
// remainder respectively, which traces to the N-61 F>K admission invariant
// and victim-selection finding no reclaimable block under tight
// overprovisioning, not to the missing-trigger defect this test pins. That
// residual is characterized separately and is explicitly out of scope here.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "FTL.h"
#include "GCAndWLUnitPageLevel.h"
#include "TSUBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::GCAndWLUnitPageLevel;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMTransaction;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::Transaction_Type;
using SSD_Components::TSUBase;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired "
	"overfull_resurrection_despite_recovered_pool";

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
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
}

// 64 blocks so a 5% GC threshold (~3 blocks) is comfortably below the ~62
// free blocks left once exactly one block (block 0) is consumed by the setup
// writes below -- the engineered "pool already recovered" state.
const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 8, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
const double kGcThreshold = 0.05;  // block_pool_gc_threshold ~= 3 blocks

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) {
		one.push_back((flash_channel_ID_type)i);
	}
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

// Same stub as test_overfull_drain_gc_barrier.cpp: somewhere for a real
// translation/dispatch to submit to, and -- critically for this test --
// Schedule() never actually issues anything to a chip, so a dispatched write
// never accrues an Ongoing_user_program_count that would make its block
// permanently ineligible for GC (CanExecuteGcWl). The address-mapping and
// block-bookkeeping side effects of a real write (bitmaps, invalid counts,
// frontier rollover) are genuine; only chip-level execution is stubbed.
class StubTsu : public TSUBase
{
public:
	StubTsu(FTL* ftl)
		: TSUBase("gcres.tsu", ftl, /*controller*/ nullptr,
			SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER,
			Flash_Technology_Type::SLC, kChannels, kChips, kDies, kPlanes,
			/*eraseSuspension*/ false, /*programSuspension*/ false,
			/*oneShotProgramming*/ false, 0, 0, 0) {}
	void Schedule() override { schedules++; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	unsigned int schedules = 0;
protected:
	bool serviceReadTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceWriteTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceEraseTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
};

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(FTL* ftl, SSD_Components::FlashBlockManagerBase* bm)
		: AddressMappingUnitPageLevel("gcres.amu", ftl, /*phy*/ nullptr, bm,
			/*ideal_mapping_table*/ false, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice()) {}
	using AddressMappingUnitPageLevel::Write_transactions_for_overfull_planes;
	using AddressMappingUnitPageLevel::mangeUnsuccessfulTranslation;
	using AddressMappingUnitPageLevel::AssignPpaAndDispatch;

	std::list<NVMTransactionFlashWR*>& overfull()
	{
		return Write_transactions_for_overfull_planes[0][0][0][0];
	}
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa)
{
	PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
	return new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		/*bytes*/ kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, 0), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
}

// Dispatch one write and -- since StubTsu never calls back through the PHY
// completion signal that normally decrements Ongoing_user_program_count
// (GCAndWLUnitBase::handleTransactionServicedSignalFromPHY, unreachable
// without a real controller/chip model behind it) -- simulate that
// completion directly. Without this every written block keeps a nonzero
// Ongoing_user_program_count forever, which makes isSafeGcWlCandidate
// refuse EVERY block as a GC victim regardless of this investigation's
// fix, for a reason that has nothing to do with what this test pins.
void dispatchAndComplete(AmuProbe& amu, FlashBlockManagerMultiStream& bm, NVMTransactionFlashWR* tr)
{
	std::list<NVMTransaction*> one;
	one.push_back(tr);
	amu.AssignPpaAndDispatch(one);
	if (tr->physicalAddressDetermined) {
		bm.ProgramTransactionServiced(tr->address);
	}
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	DeviceStats& ftl_stats = newDeviceStats();
	FTL ftl("gcres.ftl", /*data_cache*/ nullptr, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, kSectorsPerPage, /*read_latency*/ 1000, /*program_latency*/ 10000,
		kOverprovisioning, /*max_erase*/ 1000, /*seed*/ 1, ftl_stats);
	FlashBlockManagerMultiStream bm(nullptr, 1000, kStreams,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
	StubTsu tsu(&ftl);
	AmuProbe amu(&ftl, &bm);
	GCAndWLUnitPageLevel gc("gcres.gc", &amu, &bm, &tsu, /*flash_controller*/ nullptr,
		GC_Block_Selection_Policy_Type::GREEDY, kGcThreshold,
		/*preemptible_gc_enabled*/ false, /*gc_hard_threshold*/ 0.0,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages, kSectorsPerPage,
		/*use_copyback*/ false, /*rho*/ 0.5, ftl_stats, /*max_ongoing_gc_reqs_per_plane*/ 4,
		/*dynamic_wl*/ false, /*static_wl*/ false, /*static_wl_threshold*/ 100, /*seed*/ 1);
	ftl.BlockManager = &bm;
	ftl.TSU = &tsu;
	ftl.Address_Mapping_Unit = &amu;
	ftl.GC_and_WL_Unit = &gc;
	// The block manager keeps its OWN gc_and_wl_unit pointer (constructor-only,
	// protected) separate from FTL's -- production resolves the circular
	// dependency (the block manager must exist before the GC unit that takes
	// it, which must exist before this wiring) via this same setter, right
	// after constructing the GC unit (StorageSubsystemBuilder.cpp).
	bm.SetGCAndWLUnit(&gc);

	const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);

	// 1. Fill block 0's frontier (kPages writes to distinct LPAs), then
	//    overwrite every one of them -- invalidating every page in block 0 and
	//    rolling the frontier to block 1. Block 0 is now full, fully invalid
	//    (every write is a stand-in for the many such blocks a real KvGen run
	//    under the Phase 5 fixtures produces), not a frontier, and has no
	//    ongoing program/read/gc activity: a genuinely reclaimable GREEDY
	//    victim whose erase needs no page relocation at all -- deliberately,
	//    so this test exercises real victim selection and a real erase
	//    submission without needing a flash-metadata-reading controller
	//    stub behind it (SetBarrierForAccessingPhysicalBlock only reads
	//    per-page metadata for pages IsPageValid reports true, and this
	//    block has none).
	for (LPA_type lpa = 0; lpa < kPages; lpa++) {
		dispatchAndComplete(amu, bm, makeWrite(lpa));
	}
	for (LPA_type lpa = 0; lpa < kPages; lpa++) {
		dispatchAndComplete(amu, bm, makeWrite(lpa));
	}

	// 2. The free pool is now ~62/64 blocks -- far above the ~3-block
	//    (5%) GC threshold -- confirmed directly rather than assumed, since
	//    this is the precondition the whole test depends on: the OLD,
	//    single-condition gate in CheckGcRequired must see a comfortably
	//    recovered pool, not an accidentally-still-low one.
	const unsigned int free_pool = bm.GetPoolSize(plane);
	check(free_pool > 50,
	      "setup: the free-block pool is comfortably recovered after one block's worth of writes",
	      "free_pool=" + std::to_string(free_pool));

	// 3. Park a write via the exact function production hits when a plane is
	//    out of free pages -- no free pages need actually be exhausted here;
	//    this white-box call is the same one test_overfull_drain_gc_barrier.cpp
	//    uses to engineer the parked state directly.
	check(ftl_stats.Total_gc_executions == 0,
	      "setup: no GC has run yet");
	NVMTransactionFlashWR* parked = makeWrite(/*lpa*/ 30);
	amu.mangeUnsuccessfulTranslation(parked);
	check(amu.overfull().size() == 1,
	      "the write is parked for its overfull plane");

	// 4. THE ASSERTION. Under the pre-fix gate (free_block_pool_size <
	//    block_pool_gc_threshold alone), a comfortably recovered pool means
	//    CheckGcRequired returns immediately and nothing runs. With this
	//    investigation's fix, the parking call itself asks
	//    HasOverfullPendingTransactions and admits an episode -- observable
	//    here as Total_gc_executions advancing without any further event.
	check(ftl_stats.Total_gc_executions == 1,
	      "GC is admitted for the parked plane despite its already-recovered pool",
	      "Total_gc_executions=" + std::to_string(ftl_stats.Total_gc_executions));

	// 5. NO FALSE POSITIVES: a plane with nothing parked and a recovered pool
	//    must not have GC admitted gratuitously by the same code path.
	{
		NVMTransactionFlashWR* ordinary = makeWrite(/*lpa*/ 40);
		std::list<NVMTransaction*> one;
		one.push_back(ordinary);
		const unsigned long before = ftl_stats.Total_gc_executions;
		amu.AssignPpaAndDispatch(one);
		check(ftl_stats.Total_gc_executions == before,
		      "an ordinary, placeable write does not itself trigger a gratuitous GC episode",
		      "before=" + std::to_string(before) + " after=" + std::to_string(ftl_stats.Total_gc_executions));
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
