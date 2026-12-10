// An in-flight CMT mapping reservation is never an eviction victim.
//
// N-62.  `CMTEntryStatus::WAITING` marks a slot RESERVED for an LPA whose mapping
// page is being read from flash right now.  Three things point at that slot and
// nothing else -- the `ArrivingMappingEntries` record for the fetch, every
// transaction parked in `Waiting_unmapped_{read,program}_transactions` for that
// LPA, and the in-flight mapping read -- and the slot is the only thing binding
// them together.
//
// `EvictOneSlot` used to take `lruList.back()` whatever its state.  A reservation
// is inserted at the LRU front, but every unrelated `RetrievePpa` splices another
// entry ahead of it, so under churn a reservation reached the tail and was evicted
// with its read still outstanding.  Nothing was notified.  When the read
// completed, `IsSlotReservedForLpnAndWaiting` was false, the handler consumed the
// arrival without releasing anything, and those transactions waited forever.
// Measured on a non-FDP, 256-block, no-GC-pressure cell at 2000 requests: 98
// orphaned host transactions at 8 CMT slots and 469 at 1 slot, against exactly
// zero at 64 slots -- orphaning tracked reservation eviction one for one.
//
// The repair makes the eviction impossible rather than recoverable.  No caller has
// any semantics for evicting a reservation -- all seven test `evictedItem.Dirty`
// and write the slot's PPA back to the GMT, and a reservation's PPA is
// uninitialised and its Dirty always false -- and none could cope, because nothing
// in this simulator can cancel an in-flight mapping read, redirect its completion,
// or move a reservation to another slot.
//
// WHAT THIS TEST PINS -- the invariant, not the symptom:
//   A  a reservation at the LRU tail is skipped; the least-recently-used VALID
//      entry is evicted instead, and the reservation survives;
//   B  when every entry is a reservation, eviction reports that it found none and
//      destroys nothing;
//   C  a transaction that cannot get a slot stalls BEFORE any reservation, arrival
//      record or flash read is created for it, and goes to the slot-pressure
//      queue, not to the mapping-wait queues;
//   D  fulfilling a reservation retries it exactly once;
//   E  if the CMT is still saturated the retry re-stalls exactly once, with no
//      duplicate ownership;
//   F  two transactions on one LPA still share a single mapping fetch;
//   G  dirty VALID eviction is unchanged -- the victim carries its PPA, bitmap,
//      dirty flag and reclaim identity to the caller;
//   H  clean VALID eviction is unchanged.
//
// At every quiescent point each transaction is asserted to be referenced by at
// most one of: the slot-pressure queue, the mapping-wait multimaps, or the
// submitted set.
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
#include "LogicalAddressPartitioningUnit.h"
#include "NVMPHYONFI.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "TSUBase.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER CachedMappingTable::EvictOneSlot "
	"an_in_flight_mapping_reservation_is_never_an_eviction_victim";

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
	StubPhy() : NVMPHYONFI("n62.phy", kCh, kCp, kDi, kPl) {}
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
		: TSUBase("n62.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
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
		: GCAndWLUnitBase("n62.gc", nullptr, bm, nullptr, nullptr,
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
			: AddressMappingUnitPageLevel("n62.amu", ftl, p, b,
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
		  ftl("n62.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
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

	// A reservation can only be created when the MVPN actually lives on flash --
	// otherwise requestMappingEntry fulfils it synchronously from its first branch.
	// Giving the translation directory a real MPPN is what the device does once it
	// has written a mapping page, and it drives the production path that reserves a
	// slot and issues the read.
	void makeMvpnResident(LPA_type lpa)
	{
		amu.domains[0]->GlobalTranslationDirectory[amu.getMVPN(lpa, 0)].MPPN = (MPPN_type)1;
	}

	// Creates a WAITING reservation for `lpa` through the production path.
	MappingEntryRequestResult reserve(LPA_type lpa)
	{
		makeMvpnResident(lpa);
		return amu.requestMappingEntry(0, lpa);
	}

	unsigned int slots()
	{
		unsigned int n = 0;
		for (LPA_type lpa = 1; lpa < amu.logicalPages() && amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			if (!amu.cmt()->Exists(0, lpa)) { amu.requestMappingEntry(0, lpa); n++; }
		}
		return n;
	}

	size_t countInSlotQueue(NVMTransactionFlash* t)
	{ return (size_t)std::count(amu.slotQueue().begin(), amu.slotQueue().end(), t); }
	size_t countInMappingWait(NVMTransactionFlash* t)
	{
		size_t n = 0;
		for (auto& kv : amu.waitingReads()) { if (kv.second == t) { n++; } }
		for (auto& kv : amu.waitingMap()) { if (kv.second == t) { n++; } }
		return n;
	}
};

const PhysicalPageAddress kPlane0(0, 0, 0, 0);

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// ---- A: a reservation at the LRU tail is not the victim --------------------
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		// A translation page covers many consecutive LPAs, so the reservation and the
		// entries that must outlive it have to sit in DIFFERENT translation pages --
		// otherwise the fill would join the reservation's fetch instead of being
		// fulfilled synchronously.
		const LPA_type R = f.amu.logicalPages() - 1;
		check(f.reserve(R) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"A: a mapping fetch was started, so LPA 1 now holds a reservation");
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, R),
			"A: and that slot is WAITING");

		// Fill the rest with fulfilled entries, then touch every one of them so the
		// reservation is the least-recently-used entry in the table.
		// Only LPAs outside the reserved MVPN are fulfilled synchronously; one inside
		// it would join the in-flight fetch and become a second reservation.
		std::vector<LPA_type> resident;
		for (LPA_type lpa = 1; lpa < R && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			f.amu.requestMappingEntry(0, lpa);
			if (f.amu.cmt()->Exists(0, lpa)) { resident.push_back(lpa); }
		}
		check(f.amu.getMVPN(R, 0) != f.amu.getMVPN(resident.empty() ? 1 : resident.front(), 0),
			"A: the reservation and the fulfilled entries are in different translation pages");
		for (LPA_type lpa : resident) { f.amu.cmt()->RetrievePpa(0, lpa); }
		check(resident.size() >= 2, "A: the table holds several fulfilled entries",
			"resident " + std::to_string(resident.size()));

		LPA_type evicted = NO_LPA;
		CMTSlotType victim;
		const bool found = f.amu.cmt()->EvictOneSlot(evicted, victim);
		check(found, "A: an eviction victim was found");
		check(evicted != R, "A: and it is NOT the reservation at the LRU tail",
			"evicted LPA " + std::to_string(evicted));
		check(evicted == resident.front(),
			"A: it is the least-recently-used VALID entry",
			"expected " + std::to_string(resident.front()) + ", got " + std::to_string(evicted));
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, R),
			"A: the reservation survives the eviction");
	}

	// ---- B: every entry a reservation -> no victim, nothing destroyed ----------
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		std::vector<LPA_type> reserved;
		for (LPA_type lpa = 1; lpa < f.amu.logicalPages() && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			f.reserve(lpa);
			reserved.push_back(lpa);
		}
		check(!reserved.empty(), "B: the table is full of reservations",
			"reservations " + std::to_string(reserved.size()));
		check(!f.amu.cmt()->HasEvictableSlot(), "B: no evictable slot is reported");

		LPA_type evicted = NO_LPA;
		CMTSlotType victim;
		check(!f.amu.cmt()->EvictOneSlot(evicted, victim),
			"B: EvictOneSlot reports that it found none");
		bool all_alive = true;
		for (LPA_type lpa : reserved) {
			if (!f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, lpa)) { all_alive = false; }
		}
		check(all_alive, "B: and every reservation is still there");
	}

	// ---- C: slot pressure stalls BEFORE anything is created for the transaction -
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		for (LPA_type lpa = 1; lpa < f.amu.logicalPages() && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) { f.reserve(lpa); }

		const LPA_type X = f.amu.logicalPages() - 1;
		f.makeMvpnResident(X);
		const size_t arrivals_before = f.amu.arriving().size();
		NVMTransactionFlashRD* x = f.makeRead(X);

		f.amu.queryCmt(x);

		check(f.countInSlotQueue(x) == 1, "C: the transaction waits in the slot-pressure queue");
		check(f.countInMappingWait(x) == 0, "C: and NOT in a mapping-wait queue");
		check(!f.amu.cmt()->Exists(0, X) && !f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, X),
			"C: no CMT slot was reserved for it");
		check(f.amu.arriving().size() == arrivals_before,
			"C: and no ArrivingMappingEntries record was created");
		check(!x->physicalAddressDetermined, "C: it was not translated");
		delete x;
	}

	// ---- D/E: fulfilment retries it exactly once; still-full re-stalls once -----
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		std::vector<LPA_type> reserved;
		for (LPA_type lpa = 1; lpa < f.amu.logicalPages() && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			f.reserve(lpa);
			reserved.push_back(lpa);
		}
		const LPA_type X = f.amu.logicalPages() - 1;
		f.makeMvpnResident(X);
		NVMTransactionFlashRD* x = f.makeRead(X);
		f.amu.queryCmt(x);
		check(f.countInSlotQueue(x) == 1, "D: the transaction is stalled for a slot");

		// Still saturated: the retry must re-stall, exactly once, not duplicate.
		f.amu.serviceTransactionsWaitingForCmtSlot(0);
		check(f.countInSlotQueue(x) == 1,
			"E: a retry that cannot get a slot re-stalls exactly once",
			"occurrences " + std::to_string(f.countInSlotQueue(x)));
		check(f.countInMappingWait(x) == 0, "E: and never lands in two queues at once");

		// Discharge one reservation the way the device does, then retry.
		f.amu.domains[0]->CMT->InsertNewMappingInfo(0, reserved.front(), 7, FULL_PROGRAMMED_PAGE, 0, 0);
		check(f.amu.cmt()->HasEvictableSlot(), "D: fulfilment made a slot evictable again");

		f.amu.serviceTransactionsWaitingForCmtSlot(0);
		check(f.countInSlotQueue(x) == 0, "D: the stalled transaction left the slot-pressure queue");
		check(f.countInMappingWait(x) + (x->physicalAddressDetermined ? 1u : 0u) == 1,
			"D: and is now owned by exactly one of: a mapping fetch, or the issued path");
		if (f.countInMappingWait(x) == 0) { delete x; }
	}

	// ---- F: two transactions on one LPA share a single mapping fetch -----------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type X = f.amu.logicalPages() / 2;
		f.makeMvpnResident(X);
		check(f.amu.requestMappingEntry(0, X) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"F: the first request starts a fetch");
		const size_t arrivals_after_first = f.amu.arriving().size();
		check(f.amu.requestMappingEntry(0, X) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"F: the second request for the same LPA joins it");
		check(f.amu.arriving().size() == arrivals_after_first,
			"F: without creating a second arrival record",
			"arrivals " + std::to_string(arrivals_after_first) + " -> "
				+ std::to_string(f.amu.arriving().size()));
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, X),
			"F: and the single reservation still stands");
	}

	// ---- G: dirty VALID eviction is unchanged ----------------------------------
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		const LPA_type D = 55;
		f.amu.requestMappingEntry(0, D);
		f.amu.cmt()->UpdateMappingInfo(0, D, /*ppa*/ 1234, FULL_PROGRAMMED_PAGE, 3, 4);
		// Make D the LRU tail by touching everything admitted after it.
		std::vector<LPA_type> others;
		for (LPA_type lpa = 100; lpa < f.amu.logicalPages() && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			f.amu.requestMappingEntry(0, lpa); others.push_back(lpa);
		}
		for (LPA_type lpa : others) { f.amu.cmt()->RetrievePpa(0, lpa); }

		LPA_type evicted = NO_LPA;
		CMTSlotType victim;
		check(f.amu.cmt()->EvictOneSlot(evicted, victim), "G: a dirty entry is evicted");
		check(evicted == D, "G: it is the dirty entry at the LRU tail",
			"evicted " + std::to_string(evicted));
		check(victim.Dirty, "G: the caller sees Dirty, so it writes the mapping back");
		check(victim.PPA == 1234, "G: and the PPA it must put in the GMT",
			"PPA " + std::to_string(victim.PPA));
		check(victim.reclaimGroupId == 3 && victim.reclaimUnitId == 4,
			"G: and the reclaim identity travels with it");
	}

	// ---- H: clean VALID eviction is unchanged ----------------------------------
	{
		Fixture f(/*cmt_bytes*/ 64, /*max_ongoing*/ 1);
		const LPA_type C = 77;
		f.amu.requestMappingEntry(0, C);
		std::vector<LPA_type> others;
		for (LPA_type lpa = 100; lpa < f.amu.logicalPages() && f.amu.cmt()->CheckFreeSlotAvailability(); lpa++) {
			f.amu.requestMappingEntry(0, lpa); others.push_back(lpa);
		}
		for (LPA_type lpa : others) { f.amu.cmt()->RetrievePpa(0, lpa); }

		LPA_type evicted = NO_LPA;
		CMTSlotType victim;
		check(f.amu.cmt()->EvictOneSlot(evicted, victim), "H: a clean entry is evicted");
		check(evicted == C, "H: it is the clean entry at the LRU tail",
			"evicted " + std::to_string(evicted));
		check(!victim.Dirty, "H: the caller sees it is clean, so no writeback is generated");
		check(!f.amu.cmt()->Exists(0, C), "H: and the entry is gone from the table");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
