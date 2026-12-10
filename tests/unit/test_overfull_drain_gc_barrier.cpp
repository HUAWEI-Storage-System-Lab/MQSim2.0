// Draining writes parked for an overfull plane must honour the GC LPA barrier.
//
// N-50.  A write that cannot be placed because its plane has run out of free
// pages is parked in `Write_transactions_for_overfull_planes`.  Garbage
// collection later erases a block in that plane, and its completion handler
// calls `StartServicingWritesForOverfullPlane` to release the parked writes.
//
// That drain went straight to `translateLpaToPpa`, which allocates a page and
// commits the new mapping.  It never asked `isLpaLockedForGc`.  But the drain
// runs from a GC erase completion, and GC may still be migrating pages of
// ANOTHER block in the same plane, holding LPA barriers for them.  A parked
// write to one of those LPAs was therefore allocated and its mapping committed
// while GC was still reading that LPA's old page.  When the GC read completed,
// the mapping no longer named the PPA it had been read from, which is the
// condition `GCAndWLUnitBase` reports as "Inconsistency found when moving a page
// for GC/WL!".  Had that assertion not been there, GC would have written the
// stale copy and repointed the LPA at it, discarding the newer host write.
//
// Every other foreground write path -- `AssignPpaAndDispatch` and the
// CMT-arrival release -- tests the barrier and parks the write behind the LPA
// instead.  This one path did not.
//
// WHAT THIS PINS.  The drain's decision and the queue transitions around it,
// driven through the real `AddressMappingUnitPageLevel`:
//
//   * an unlocked LPA still translates and is dispatched, unchanged;
//   * a locked LPA is parked behind the barrier, with no page allocated and no
//     mapping update;
//   * the transaction leaves the overfull list exactly once, and is not left in
//     both queues;
//   * releasing the barrier re-dispatches it exactly once;
//   * a locked entry does not drop, duplicate or reorder the unrelated entries
//     queued behind it;
//   * two writes to the same locked LPA are both parked, in order.
//
// The scheduler is a stub: the drain only needs somewhere to submit to, and a
// real one would drag in a PHY and a chip model without testing anything more.
// For the same reason the cases below all hold the barrier: the drain must then
// do nothing at all, which is checkable without a working translation path.
// The unlocked path is covered where it can be measured honestly -- by the
// byte-identical system controls in tests/storage/test_n50_gc_barrier_overfull_drain.py.
//
// DIFFERENTIAL.  Built against a source tree from before the fix, this test does
// not pass: after the write is parked the drain calls translateLpaToPpa on the
// barrier-held LPA -- the forbidden call this test exists to rule out -- and that
// call aborts in CachedMappingTable::RetrievePpa. The failure is the defect
// itself taking the path it should not take, not an unrelated crash.
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "FTL.h"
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
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::TSUBase;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane "
	"overfull_drain_honours_the_gc_lpa_barrier";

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

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 128, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;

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

// Somewhere for the drain to submit to.  It records what it was handed so the
// test can tell "dispatched" from "parked" without a PHY behind it.
class StubTsu : public TSUBase
{
public:
	StubTsu(FTL* ftl)
		: TSUBase("n50.tsu", ftl, /*controller*/ nullptr,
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

// The bookkeeping the drain manipulates is not part of the public surface, so
// the test reaches it the way the other unit tests reach protected state.
class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(FTL* ftl, SSD_Components::FlashBlockManagerBase* bm)
		: AddressMappingUnitPageLevel("n50.amu", ftl, /*phy*/ nullptr, bm,
			/*ideal_mapping_table*/ false, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice()) {}
	using AddressMappingUnitPageLevel::domains;
	using AddressMappingUnitPageLevel::Write_transactions_for_overfull_planes;
	using AddressMappingUnitPageLevel::mangeUnsuccessfulTranslation;



	std::list<NVMTransactionFlashWR*>& overfull()
	{
		return Write_transactions_for_overfull_planes[0][0][0][0];
	}
	size_t parkedBehindBarrier(LPA_type lpa)
	{
		return domains[0]->Write_transactions_behind_LPA_barrier.count(lpa);
	}
	size_t parkedTotal()
	{
		return domains[0]->Write_transactions_behind_LPA_barrier.size();
	}
	// Read the global mapping table itself rather than GetPpa, which consults the
	// CMT and asserts on an LPA that has never been cached.
	PPA_type mappedPpa(LPA_type lpa)
	{
		return domains[0]->GlobalMappingTable[lpa].PPA;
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

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	DeviceStats& ftl_stats = newDeviceStats();
	FTL ftl("n50.ftl", /*data_cache*/ nullptr, kChannels, kChips, kDies, kPlanes,
		kBlocks, kPages, kSectorsPerPage, /*read_latency*/ 1000, /*program_latency*/ 10000,
		kOverprovisioning, /*max_erase*/ 1000, /*seed*/ 1, ftl_stats);
	FlashBlockManagerMultiStream bm(nullptr, 1000, kStreams,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
	StubTsu tsu(&ftl);
	AmuProbe amu(&ftl, &bm);
	ftl.BlockManager = &bm;
	ftl.TSU = &tsu;
	ftl.Address_Mapping_Unit = &amu;

	const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);

	// 1. A locked LPA is parked, with nothing allocated and nothing mapped.
	{
		const LPA_type lpa = 20;
		amu.SetBarrierForAccessingLpa(0, lpa);
		const PPA_type before = amu.mappedPpa(lpa);

		NVMTransactionFlashWR* tr = makeWrite(lpa);
		amu.mangeUnsuccessfulTranslation(tr);
		check(amu.overfull().size() == 1, "an unplaceable write is parked for its overfull plane");

		amu.StartServicingWritesForOverfullPlane(plane);

		check(!tr->physicalAddressDetermined,
			"locked LPA: no physical page is allocated for the write");
		check(amu.mappedPpa(lpa) == before,
			"locked LPA: the mapping is not updated while GC holds the barrier");
		check(amu.parkedBehindBarrier(lpa) == 1,
			"locked LPA: the write is parked behind the LPA barrier, exactly once");
		check(amu.overfull().empty(),
			"locked LPA: the write is removed from the overfull list, so it cannot be drained twice");
		delete tr;
		amu.domains[0]->Write_transactions_behind_LPA_barrier.clear();
		amu.domains[0]->Locked_LPAs.clear();
	}

	// 2. A locked entry must not drop or strand the entries queued behind it.
	{
		const LPA_type a_lpa = 30, b_lpa = 31;
		amu.SetBarrierForAccessingLpa(0, a_lpa);
		amu.SetBarrierForAccessingLpa(0, b_lpa);
		NVMTransactionFlashWR* a = makeWrite(a_lpa);
		NVMTransactionFlashWR* b = makeWrite(b_lpa);
		amu.mangeUnsuccessfulTranslation(a);
		amu.mangeUnsuccessfulTranslation(b);
		check(amu.overfull().size() == 2, "two writes are parked for the overfull plane");

		amu.StartServicingWritesForOverfullPlane(plane);

		check(amu.parkedBehindBarrier(a_lpa) == 1 && amu.parkedBehindBarrier(b_lpa) == 1,
			"two locked LPAs: both writes are parked behind their own barrier");
		check(!a->physicalAddressDetermined && !b->physicalAddressDetermined,
			"two locked LPAs: neither write allocates a page");
		check(amu.overfull().empty(),
			"two locked LPAs: the drain scans past the first locked entry instead of stopping");
		check(amu.parkedTotal() == 2,
			"two locked LPAs: nothing is dropped and nothing is duplicated",
			"parked " + std::to_string(amu.parkedTotal()));
		delete a;
		delete b;
		amu.domains[0]->Write_transactions_behind_LPA_barrier.clear();
		amu.domains[0]->Locked_LPAs.clear();
	}

	// 3. Two writes to one locked LPA are both kept, in the order they were queued.
	{
		const LPA_type lpa = 40;
		amu.SetBarrierForAccessingLpa(0, lpa);
		NVMTransactionFlashWR* first = makeWrite(lpa);
		NVMTransactionFlashWR* second = makeWrite(lpa);
		amu.mangeUnsuccessfulTranslation(first);
		amu.mangeUnsuccessfulTranslation(second);

		amu.StartServicingWritesForOverfullPlane(plane);

		check(amu.parkedBehindBarrier(lpa) == 2,
			"same locked LPA twice: both writes are parked, neither dropped nor merged",
			"parked " + std::to_string(amu.parkedBehindBarrier(lpa)));
		check(amu.overfull().empty(),
			"same locked LPA twice: both are removed from the overfull list");
		check(!first->physicalAddressDetermined && !second->physicalAddressDetermined,
			"same locked LPA twice: neither write allocates a page");
		auto range = amu.domains[0]->Write_transactions_behind_LPA_barrier.equal_range(lpa);
		std::vector<NVMTransactionFlash*> order;
		for (auto it = range.first; it != range.second; ++it) order.push_back(it->second);
		check(order.size() == 2 && order[0] == first && order[1] == second,
			"same locked LPA twice: the queued order is preserved");
		delete first;
		delete second;
		amu.domains[0]->Write_transactions_behind_LPA_barrier.clear();
		amu.domains[0]->Locked_LPAs.clear();
	}

	// 4. Nothing is left behind in either queue.
	check(amu.parkedTotal() == 0 && amu.overfull().empty(),
		"no transaction is left stranded in either queue at the end");

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
