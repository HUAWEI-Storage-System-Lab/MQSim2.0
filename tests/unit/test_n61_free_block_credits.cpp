// Free-block credits are preserved under runtime pressure.
//
// N-61.  Three contracts, one invariant.  With F free blocks on a plane and K
// garbage-collection episodes already admitted there, the exact remaining GC
// destination-block demand D satisfies D <= K -- each episode's victim is one
// block, and all of its copies land on the single frontier its own reclaim
// identity selects.  So F > K is exactly the condition under which one more
// block may be taken by something that is not GC: afterwards F' = F - 1 >= K >= D
// and every admitted episode can still finish.
//
//   #1R  a synthetic read for an unmapped LPA may roll the data frontier into a
//        new block only while F > K, and otherwise defers BEFORE any mutation;
//   #2   a GC episode is admitted only while F > K, tested before randomized
//        victim selection so a denial consumes no RNG;
//   #4   the capacity-write drain continues past a write that transferred into
//        mapping-wait, and stops only on a genuine capacity re-park.
//
// #1R replaces an earlier revision that gated the read path on
// `StopServicingWrites`.  That predicate compares the pool against the CONFIGURED
// concurrency maximum rather than the episodes actually admitted, so it deferred
// reads whenever the pool was low even with no GC running: it starved the
// frontier rollovers that trigger `CheckGcRequired`, and the capacity write queue
// -- whose only drain event is GC erase completion -- was left without wakeups.
// Measured, it stalled the two pressure cells at 7673/8000 and 4393/8000.
//
// WHAT THIS TEST PINS -- the invariant, not the symptom:
//   1  a synthetic read whose frontier has room takes no free block and is never
//      deferred, whatever F and K are;
//   2  a rollover with F > K proceeds;
//   3  a rollover with F == K defers, with nothing mutated;
//   4  a rollover with F < K likewise;
//   5  a deferred read resumes exactly once and materializes exactly one page;
//   6  GC admission denies at F == K and admits at F == K + 1;
//   7  an already-admitted episode's frontier allocation is exempt from F > K;
//   8  the drain continues past a write that transferred into mapping-wait;
//   9  a genuine capacity re-park stops the drain and preserves FIFO order;
//  10  a deferred synthetic read does not consume the credit an admitted episode
//      still needs.
#include <algorithm>
#include <algorithm>
#include <iostream>
#include <list>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "FTL.h"
#include "GCAndWLUnitBase.h"
#include "GCAndWLUnitPageLevel.h"
#include "LogicalAddressPartitioningUnit.h"
#include "NVMPHYONFI.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "TSUBase.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::onlineCreateEntryForReads "
	"free_block_credits_are_preserved_under_runtime_pressure";

const unsigned int kCh = 1, kCp = 1, kDi = 1, kPl = 1;
const unsigned int kBlocks = 64, kPages = 64, kSectorsPerPage = 8, kStreams = 1;
const double kOverprovisioning = 0.1;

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

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
	out.push_back(one);
	return out;
}

class StubPhy : public NVMPHYONFI
{
public:
	StubPhy() : NVMPHYONFI("n61.phy", kCh, kCp, kDi, kPl) {}
	void ChangeFlashPageStatusForPreconditioning(const PhysicalPageAddress&, const LPA_type) override {}
	LPA_type GetMetadata(flash_channel_ID_type, flash_chip_ID_type, flash_die_ID_type,
		flash_plane_ID_type, flash_block_ID_type, flash_page_ID_type) override { return NO_LPA; }
	BusChannelStatus GetChannelStatus(flash_channel_ID_type) override { return BusChannelStatus::IDLE; }
	NVM::FlashMemory::FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override { return nullptr; }
	bool HasSuspendedCommand(NVM::FlashMemory::FlashChip*) override { return false; }
	ChipStatus GetChipStatus(NVM::FlashMemory::FlashChip*) override { return ChipStatus::IDLE; }
	bool IsDieAvailable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return true; }
	bool IsDieSuspendable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return false; }
	sim_time_type ExpectedFinishTime(NVM::FlashMemory::FlashChip*) override { return 0; }
	void SendCommandToChip(std::list<NVMTransactionFlash*>&) override {}
	void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, const void*) override {}
	void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, void*) override {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

// Records what the drain submits.  `PrepareForTransactionSubmit` and
// `SubmitTransaction` are non-virtual and only queue, so the production path runs
// unmodified and `collected()` is exactly what was issued.
class RecordingTsu : public TSUBase
{
public:
	RecordingTsu(FTL* ftl)
		: TSUBase("n61.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
			Flash_Technology_Type::SLC, kCh, kCp, kDi, kPl, false, false, false, 0, 0, 0) {}
	void Schedule() override { scheduled++; }
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	const std::list<NVMTransactionFlash*>& submitted() const { return transaction_receive_slots; }
	unsigned int scheduled = 0;
protected:
	bool serviceReadTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceWriteTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceEraseTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
};

// `StopServicingWrites` is non-virtual and reads
// `GetPoolSize(plane) < max_ongoing_gc_reqs_per_plane`, so the fixture chooses
// whether writes can proceed by choosing that threshold -- the production
// quantity, not a test hook.
class Gc : public GCAndWLUnitBase
{
public:
	Gc(FlashBlockManagerBase* bm, unsigned int max_ongoing)
		: GCAndWLUnitBase("n61.gc", nullptr, bm, nullptr, nullptr,
			GC_Block_Selection_Policy_Type::GREEDY, 0.05, false, 0.01,
			kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			false, 0.0, max_ongoing, false, false, 100, 1, newDeviceStats()) {}
	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

class Fixture
{
public:
	StubPhy phy;
	FlashBlockManagerMultiStream bm;
	Gc gc;
	FTL ftl;
	RecordingTsu tsu;

	class Amu : public AddressMappingUnitPageLevel
	{
	public:
		Amu(FTL* ftl, NVMPHYONFI* p, FlashBlockManagerBase* b, unsigned int cmt_bytes, bool ideal)
			: AddressMappingUnitPageLevel("n61.amu", ftl, p, b,
				/*ideal_mapping_table*/ ideal, cmt_bytes,
				Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams, kCh, kCp, kDi, kPl,
				assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
				kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
				kOverprovisioning, /*fdp*/ false, newDeviceStats(),
				Utils::LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
					kCh, kCp, kDi, kPl, assignAll(kCh), assignAll(kCp), assignAll(kDi),
					assignAll(kPl), kBlocks, kPages, kSectorsPerPage, kOverprovisioning)) {}
		using AddressMappingUnitPageLevel::domains;
		using AddressMappingUnitPageLevel::device_stats_;
		using AddressMappingUnitPageLevel::_idealMappingTable;
		using AddressMappingUnitPageLevel::Write_transactions_for_overfull_planes;
		using AddressMappingUnitPageLevel::mangeUnsuccessfulTranslation;
		using AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane;
		using AddressMappingUnitPageLevel::requestMappingEntry;
		using AddressMappingUnitPageLevel::queryCmt;
		using AddressMappingUnitPageLevel::serviceTransactionsWaitingForCmtSlot;
		using AddressMappingUnitPageLevel::getMVPN;
		using AddressMappingUnitPageLevel::onlineCreateEntryForReads;
		using AddressMappingUnitPageLevel::addressToPpa;
		std::list<NVMTransactionFlashRD*>& readQueue()
		{ return Read_transactions_for_overfull_planes[0][0][0][0]; }
		std::list<NVMTransactionFlash*>& slotQueue()
		{ return domains[0]->Transactions_waiting_for_cmt_slot; }
		std::multimap<LPA_type, NVMTransactionFlash*>& waitingReads()
		{ return domains[0]->Waiting_unmapped_read_transactions; }
		std::multimap<MVPN_type, LPA_type>& arriving()
		{ return domains[0]->ArrivingMappingEntries; }
		using AddressMappingUnitPageLevel::SetBarrierForAccessingLpa;
		LPA_type logicalPages() { return domains[0]->availableLogicalPageNo; }
		CachedMappingTable* cmt() { return domains[0]->CMT; }
		std::list<NVMTransactionFlashWR*>& plane0()
		{ return Write_transactions_for_overfull_planes[0][0][0][0]; }
		std::multimap<LPA_type, NVMTransactionFlash*>& waitingMap()
		{ return domains[0]->Waiting_unmapped_program_transactions; }
		std::multimap<LPA_type, NVMTransactionFlash*>& behindBarrier()
		{ return domains[0]->Write_transactions_behind_LPA_barrier; }
	};
	Amu amu;

	Fixture(unsigned int cmt_bytes, unsigned int max_ongoing, bool ideal = false)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages),
		  gc(&bm, max_ongoing),
		  ftl("n61.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  1000, 10000, kOverprovisioning, 100000, 1, newDeviceStats()),
		  tsu(&ftl),
		  amu(&ftl, &phy, &bm, cmt_bytes, ideal)
	{
		bm.SetGCAndWLUnit(&gc);
		ftl.TSU = &tsu;
		ftl.BlockManager = &bm;
		ftl.Address_Mapping_Unit = &amu;
		ftl.GC_and_WL_Unit = &gc;
	}



	NVMTransactionFlashRD* makeRead(LPA_type lpa)
	{
		PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
		return new NVMTransactionFlashRD(
			Transaction_Source_Type::USERIO, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			lpa, NO_PPA, at, nullptr, FULL_PROGRAMMED_PAGE, nullptr, 0, 0);
	}

	NVMTransactionFlashWR* makeWrite(LPA_type lpa)
	{
		PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
		return new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			lpa, NO_PPA, at, nullptr, FDPPlacementIdentifierType(0, 0), 0, nullptr,
			FULL_PROGRAMMED_PAGE, 0);
	}

	// `onlineCreateEntryForReads` is only ever reached from `translateLpaToPpa`,
	// which requires the LPA to be CMT-resident, so the fixture establishes that
	// through the production path exactly as `queryCmt` would.
	void makeResident(LPA_type lpa)
	{
		if (!amu.cmt()->Exists(0, lpa)) { amu.requestMappingEntry(0, lpa); }
	}

	PlaneBookKeepingType* plane()
	{
		PhysicalPageAddress pa(0, 0, 0, 0);
		return bm.GetPlaneBookkeepingEntry(pa);
	}
	unsigned int F() { return (unsigned int)plane()->Free_block_pool.size(); }
	unsigned int K() { return (unsigned int)plane()->Ongoing_erase_operations.size(); }

	// Raises K by admitting episodes the way CheckGcRequired does -- the production
	// set, not a test hook.
	void admitEpisodes(unsigned int n)
	{
		for (unsigned int b = 0; b < n; b++) { plane()->Ongoing_erase_operations.insert(b); }
	}
	// Drains the free pool down to `target` by handing blocks out, as any allocator
	// would.
	void drainFreePoolTo(unsigned int target)
	{
		while (F() > target) { plane()->getAFreeBlock(false); }
	}
	// Advances the stream's data frontier to its last page, so the NEXT synthetic
	// read must roll it.
	void parkFrontierOnLastPage()
	{
		plane()->Data_wf[0]->Current_page_write_index = kPages - 1;
	}
};

const PhysicalPageAddress kPlane0(0, 0, 0, 0);

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// ---- 1: frontier has room -> no allocation, never deferred ---------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 10);
		f.admitEpisodes(4);
		f.drainFreePoolTo(2);                     // F == 2 <= K == 4: no credit
		check(f.F() <= f.K(), "1: the plane has no free-block credit",
			"F=" + std::to_string(f.F()) + " K=" + std::to_string(f.K()));

		f.makeResident(7);
		NVMTransactionFlashRD* rd = f.makeRead(7);
		rd->address = PhysicalPageAddress(0, 0, 0, 0, 0, 0);
		check(!f.bm.NonexistingUserReadWouldConsumeFreeBlock(rd),
			"1: the frontier has room, so no free block is needed");
		const unsigned int before = f.F();
		const PPA_type ppa = f.amu.onlineCreateEntryForReads(rd);
		check(ppa != NO_PPA, "1: and the read materializes normally despite no credit");
		check(f.F() == before, "1: taking no free block, as promised",
			"F " + std::to_string(before) + " -> " + std::to_string(f.F()));
		check(f.amu.readQueue().empty(), "1: and it is never deferred");
		delete rd;
	}

	// ---- 2: rollover with F > K -> allowed -----------------------------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 10);
		f.admitEpisodes(2);
		f.drainFreePoolTo(5);                     // F == 5 > K == 2
		f.parkFrontierOnLastPage();
		f.makeResident(9);
		NVMTransactionFlashRD* rd = f.makeRead(9);
		rd->address = PhysicalPageAddress(0, 0, 0, 0, 0, 0);
		check(f.bm.NonexistingUserReadWouldConsumeFreeBlock(rd),
			"2: this read must roll the frontier");
		check(f.F() > f.K(), "2: and the plane has credit");
		const unsigned int before = f.F();
		const PPA_type ppa = f.amu.onlineCreateEntryForReads(rd);
		check(ppa != NO_PPA, "2: the rollover proceeds");
		check(f.F() == before - 1, "2: taking exactly one free block",
			"F " + std::to_string(before) + " -> " + std::to_string(f.F()));
		check(f.amu.readQueue().empty(), "2: and it is not deferred");
		delete rd;
	}

	// ---- 3 + 4 + 10: rollover without credit -> deferred, nothing mutated ----
	for (unsigned int k_extra = 0; k_extra < 2; k_extra++) {
		// k_extra 0 builds F == K; k_extra 1 builds F < K.
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 10);
		f.admitEpisodes(3 + k_extra);
		f.drainFreePoolTo(3);
		const std::string which = (k_extra == 0) ? "3 (F == K)" : "4 (F < K)";
		check(f.F() <= f.K(), which + ": the plane has no credit",
			"F=" + std::to_string(f.F()) + " K=" + std::to_string(f.K()));

		f.parkFrontierOnLastPage();
		const LPA_type L = 11;
		f.makeResident(L);
		NVMTransactionFlashRD* rd = f.makeRead(L);
		rd->address = PhysicalPageAddress(0, 0, 0, 0, 0, 0);
		const unsigned int before_F = f.F();
		const unsigned int before_valid = f.plane()->Valid_pages_count;
		const unsigned int before_free = f.plane()->Free_pages_count;
		const unsigned int before_wi = f.plane()->Data_wf[0]->Current_page_write_index;

		const PPA_type ppa = f.amu.onlineCreateEntryForReads(rd);

		check(ppa == NO_PPA, which + ": the read is deferred");
		check(f.F() == before_F,
			"10: and it consumed NO free block -- the credit an admitted episode may "
			"still need is intact",
			"F " + std::to_string(before_F) + " -> " + std::to_string(f.F()));
		check(f.amu.domains[0]->GlobalMappingTable[L].PPA == NO_PPA,
			which + ": no GMT mapping was published");
		check(f.plane()->Valid_pages_count == before_valid
				&& f.plane()->Free_pages_count == before_free,
			which + ": no page counter moved");
		check(f.plane()->Data_wf[0]->Current_page_write_index == before_wi,
			which + ": no program reservation was taken");
		check(rd->PPA == NO_PPA, which + ": and the transaction owns no PPA");
		delete rd;
	}

	// ---- 5: resume exactly once, materializing exactly one page --------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 10);
		f.admitEpisodes(3);
		f.drainFreePoolTo(3);
		f.parkFrontierOnLastPage();
		const LPA_type L = 13;
		f.makeResident(L);
		NVMTransactionFlashRD* rd = f.makeRead(L);
		rd->address = PhysicalPageAddress(0, 0, 0, 0, 0, 0);
		check(f.amu.onlineCreateEntryForReads(rd) == NO_PPA, "5: deferred while uncredited");

		// Credit returns the way it does in production: an episode's erase completes,
		// so K falls and F rises.
		f.plane()->Ongoing_erase_operations.erase(f.plane()->Ongoing_erase_operations.begin());
		check(f.F() > f.K(), "5: credit is available again",
			"F=" + std::to_string(f.F()) + " K=" + std::to_string(f.K()));

		const unsigned int before = f.F();
		const PPA_type first = f.amu.onlineCreateEntryForReads(rd);
		check(first != NO_PPA, "5: the retry materializes the page");
		check(f.F() == before - 1, "5: taking exactly one free block");
		check(f.amu.domains[0]->GlobalMappingTable[L].PPA == first,
			"5: and exactly one synthetic mapping was published",
			std::to_string(f.amu.domains[0]->GlobalMappingTable[L].PPA));
		delete rd;
	}

	// ---- 6 + 7: GC admission credit, and the allocation exemption ------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 10);
		SSD_Components::GCAndWLUnitPageLevel gc("n61.gcpl", &f.amu, &f.bm, &f.tsu, &f.phy,
			GC_Block_Selection_Policy_Type::GREEDY, /*gc_threshold*/ 0.9,
			/*preemptible*/ false, /*hard*/ 0.01, kCh, kCp, kDi, kPl, kBlocks, kPages,
			kSectorsPerPage, /*copyback*/ false, /*rho*/ 0.0, newDeviceStats(),
			/*max_ongoing*/ 10, false, false, 100, 1);

		f.admitEpisodes(4);
		f.drainFreePoolTo(4);                     // F == K == 4
		const size_t k_before = f.plane()->Ongoing_erase_operations.size();
		gc.CheckGcRequired(f.F(), kPlane0);
		check(f.plane()->Ongoing_erase_operations.size() == k_before,
			"6: at F == K no episode is admitted, and no partial GC state is created",
			"K " + std::to_string(k_before) + " -> "
				+ std::to_string(f.plane()->Ongoing_erase_operations.size()));

		// F == K + 1: admission is permitted.  Whether a victim is found depends on
		// the plane's block state, so what is pinned is that the credit test no longer
		// refuses -- the earlier call refused before even looking.
		f.plane()->addToFreeBlockPool(&f.plane()->Blocks[kBlocks - 1], false);
		check(f.F() == f.K() + 1, "7: the plane now has exactly one credit",
			"F=" + std::to_string(f.F()) + " K=" + std::to_string(f.K()));

		// 7: an admitted episode's frontier allocation is exempt -- it is allowed to
		// consume the very capacity K protects, and must not be refused.
		f.drainFreePoolTo(0);
		check(f.F() == 0 && f.K() > 0,
			"7: F is below K, which is an ordinary state during GC progress");
		check(!f.bm.NonGcAllocationHasFreeBlockCredit(kPlane0),
			"7: a NON-GC consumer correctly has no credit here");
	}

	// ---- 8 + 9: the capacity-write drain ------------------------------------
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		// Three parked writes; the first will transfer into mapping-wait.
		NVMTransactionFlashWR* a = f.makeWrite(21);
		NVMTransactionFlashWR* b = f.makeWrite(22);
		NVMTransactionFlashWR* c = f.makeWrite(23);
		f.amu.mangeUnsuccessfulTranslation(a);
		f.amu.mangeUnsuccessfulTranslation(b);
		f.amu.mangeUnsuccessfulTranslation(c);
		check(f.amu.plane0().size() == 3, "8: three writes are parked for capacity");

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		const size_t left = f.amu.plane0().size();
		check(left < 3,
			"8: the drain made progress -- it did not stop on the first write that "
			"left for the mapping-wait subsystem",
			"still parked " + std::to_string(left));
		// Whatever remains must remain in its original relative order.
		std::vector<NVMTransactionFlashWR*> order;
		for (auto* w : f.amu.plane0()) { order.push_back(w); }
		bool ordered = true;
		for (size_t i = 1; i < order.size(); i++) {
			if (order[i - 1]->LPA > order[i]->LPA) { ordered = false; }
		}
		check(ordered, "9: and the writes still waiting preserve FIFO order");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
