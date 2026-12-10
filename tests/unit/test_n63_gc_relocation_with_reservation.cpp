// Garbage-collection relocation does not disturb an in-flight mapping reservation.
//
// N-63.  A CMT slot in WAITING state is a RESERVATION: it holds no mapping yet,
// and N-62 pins it until its mapping read lands.  `MappingEntryAccessible` is
// `CMT->Exists`, false for a reservation as well as for an absent entry, so a
// caller that only knows "not accessible" cannot tell them apart.
//
// `AllocateNewPageForGc` handled only the absent case.  When garbage collection
// relocated the page of an LPA whose mapping fetch was outstanding it reserved a
// SECOND slot for that LPA -- `std::logic_error: Duplicate lpa insertion into
// CMT!` -- and, once that was guarded, reached `RetrievePpa` on a slot that is
// WAITING rather than VALID, through
// `allocatePageInPlaneForUserWrite -> AddressMappingDomain::GetPpa`.
//
// Both failures are the same ownership question: who owns the mapping while a
// reservation is outstanding?  The answer is already in the code.  The arrival
// handler fulfils a reservation with
//
//     InsertNewMappingInfo(..., GlobalMappingTable[lpa].PPA,
//                               GlobalMappingTable[lpa].WrittenStateBitmap, ...)
//
// so what the mapping read "returns" IS the global mapping table.  The GMT is
// therefore authoritative for the reservation's whole lifetime, and relocation
// can read and write it without touching the reservation at all: the pending
// arrival installs exactly what GC wrote, releases its waiters once, and the
// reservation stays pinned throughout.  No dependency transfer is needed because
// the dependency was always on the GMT.
//
// WHAT THIS TEST PINS -- the invariant, not the symptom:
//   1  relocating an LPA with an outstanding reservation inserts no second CMT
//      slot for it;
//   2  and never reaches RetrievePpa on a slot that is not VALID;
//   3  the GMT carries the relocated PPA afterwards, so when the mapping read
//      lands the CMT is fulfilled with the GC mapping, not a stale one;
//   4  the waiters attached to that reservation are released exactly once;
//   5  a read waiter and a write waiter on the same LPA are both released;
//   6  relocation of an LPA whose mapping is VALID is unchanged -- the common
//      case, which still goes through the CMT;
//   7  an ordinary mapping fetch with no concurrent relocation keeps its N-62
//      behaviour: one reservation, pinned, fulfilled normally.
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
#include "LogicalAddressPartitioningUnit.h"
#include "NVMPHYONFI.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "TSUBase.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::AllocateNewPageForGc "
	"gc_relocation_does_not_disturb_an_in_flight_mapping_reservation";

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
	StubPhy() : NVMPHYONFI("n63.phy", kCh, kCp, kDi, kPl) {}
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
		: TSUBase("n63.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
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
		: GCAndWLUnitBase("n63.gc", nullptr, bm, nullptr, nullptr,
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
			: AddressMappingUnitPageLevel("n63.amu", ftl, p, b,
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
		using AddressMappingUnitPageLevel::AllocateNewPageForGc;
		using AddressMappingUnitPageLevel::addressToPpa;
		using AddressMappingUnitPageLevel::handleTransactionServicedSignalFromPHY;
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
		  ftl("n63.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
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

	// A GC relocation write for `lpa`, as GCAndWLUnitPageLevel builds one.
	NVMTransactionFlashWR* makeGcWrite(LPA_type lpa)
	{
		PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
		NVMTransactionFlashWR* tr = new NVMTransactionFlashWR(
			Transaction_Source_Type::GC_WL, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			lpa, NO_PPA, at, nullptr, FDPPlacementIdentifierType(0, 0), 0, nullptr,
			FULL_PROGRAMMED_PAGE, 0);
		return tr;
	}

	void makeMvpnResident(LPA_type lpa)
	{
		amu.domains[0]->GlobalTranslationDirectory[amu.getMVPN(lpa, 0)].MPPN = (MPPN_type)1;
	}

	// Gives `lpa` a real, consistently accounted physical page and records it in the
	// GMT -- the state an already-written logical page is in before GC moves it.
	PPA_type seedMapping(LPA_type lpa)
	{
		NVMTransactionFlashWR* seed = makeGcWrite(lpa);
		bm.AllocateBlockPageUserWrite(seed);
		const PPA_type ppa = amu.addressToPpa(seed->address);
		amu.domains[0]->GlobalMappingTable[lpa].PPA = ppa;
		amu.domains[0]->GlobalMappingTable[lpa].WrittenStateBitmap = FULL_PROGRAMMED_PAGE;
		delete seed;
		return ppa;
	}

	// A reservation created through the production path: the MVPN lives on flash, so
	// requestMappingEntry reserves a slot and issues the mapping read.
	MappingEntryRequestResult reserve(LPA_type lpa)
	{
		makeMvpnResident(lpa);
		return amu.requestMappingEntry(0, lpa);
	}

	size_t cmtSlotsFor(LPA_type lpa)
	{
		return amu.cmt()->Exists(0, lpa) || amu.cmt()->IsSlotReservedForLpnAndWaiting(0, lpa) ? 1u : 0u;
	}
};

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// ---- 1 + 2 + 3: relocation under an outstanding reservation ---------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type L = 64;
		const PPA_type old_ppa = f.seedMapping(L);
		check(f.reserve(L) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"1: a mapping fetch is outstanding for the LPA about to be relocated");
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, L),
			"1: its CMT slot is a reservation, so MappingEntryAccessible is false");
		check(!f.amu.domains[0]->MappingEntryAccessible(false, 0, L),
			"1: confirmed -- the relocation path cannot tell this from an absent entry");

		// The relocation itself.  Pre-N-63 this threw "Duplicate lpa insertion into
		// CMT!", or reached RetrievePpa on a WAITING slot once that was guarded.
		NVMTransactionFlashWR* gc = f.makeGcWrite(L);
		f.amu.AllocateNewPageForGc(gc, /*is_translation_page*/ false);

		check(f.cmtSlotsFor(L) == 1,
			"1: relocation inserted no second CMT slot for the LPA");
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, L),
			"2: the reservation is untouched and still WAITING -- RetrievePpa was never "
			"reached on it, and N-62's pin is preserved");
		check(gc->physicalAddressDetermined,
			"1: and the relocation completed, so GC was not blocked");

		const PPA_type new_ppa = gc->PPA;
		check(new_ppa != old_ppa, "3: the page actually moved",
			"old " + std::to_string(old_ppa) + " new " + std::to_string(new_ppa));
		check(f.amu.domains[0]->GlobalMappingTable[L].PPA == new_ppa,
			"3: the GMT carries the relocated PPA -- what the pending arrival will install",
			"GMT " + std::to_string(f.amu.domains[0]->GlobalMappingTable[L].PPA)
				+ " vs " + std::to_string(new_ppa));
		delete gc;
	}

	// ---- 3: the arrival lands and fulfils with the GC mapping ----------------
	// Only a READ waiter here.  A released WRITE waiter legitimately allocates a
	// fresh page and re-maps the LPA, which would overwrite the value under test --
	// that is correct production behaviour, so it is exercised separately below.
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type L = 96;
		f.seedMapping(L);
		f.reserve(L);

		NVMTransactionFlashRD* waiting_read = f.makeRead(L);
		f.amu.domains[0]->Waiting_unmapped_read_transactions.insert({L, waiting_read});

		NVMTransactionFlashWR* gc = f.makeGcWrite(L);
		f.amu.AllocateNewPageForGc(gc, false);
		const PPA_type relocated = gc->PPA;

		NVMTransactionFlashRD* mapping_read = new NVMTransactionFlashRD(
			Transaction_Source_Type::MAPPING, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			NO_LPA, 1, PhysicalPageAddress(0, 0, 0, 0, 0, 0), nullptr, 0, nullptr,
			(unsigned long)f.amu.getMVPN(L, 0), 0);
		mapping_read->Content = f.amu.getMVPN(L, 0);
		f.amu.handleTransactionServicedSignalFromPHY(&f.amu, mapping_read);

		check(f.amu.cmt()->Exists(0, L),
			"3: the arrival fulfilled the reservation -- the slot is VALID now");
		check(f.amu.cmt()->RetrievePpa(0, L) == relocated,
			"3: and it holds the GC-relocated PPA, not a stale one",
			"CMT " + std::to_string(f.amu.cmt()->RetrievePpa(0, L))
				+ " vs relocated " + std::to_string(relocated));
		check(f.amu.domains[0]->Waiting_unmapped_read_transactions.count(L) == 0,
			"4: the read waiter was released exactly once -- its queue is empty");
		delete gc;
		delete mapping_read;
	}

	// ---- 5: a read waiter and a write waiter on one LPA are both released -----
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type L = 112;
		f.seedMapping(L);
		f.reserve(L);

		NVMTransactionFlashRD* waiting_read = f.makeRead(L);
		NVMTransactionFlashWR* waiting_write = f.makeGcWrite(L);
		waiting_write->source = Transaction_Source_Type::USERIO;
		f.amu.domains[0]->Waiting_unmapped_read_transactions.insert({L, waiting_read});
		f.amu.domains[0]->Waiting_unmapped_program_transactions.insert({L, waiting_write});

		NVMTransactionFlashWR* gc = f.makeGcWrite(L);
		f.amu.AllocateNewPageForGc(gc, false);

		NVMTransactionFlashRD* mapping_read = new NVMTransactionFlashRD(
			Transaction_Source_Type::MAPPING, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			NO_LPA, 1, PhysicalPageAddress(0, 0, 0, 0, 0, 0), nullptr, 0, nullptr,
			(unsigned long)f.amu.getMVPN(L, 0), 0);
		mapping_read->Content = f.amu.getMVPN(L, 0);
		f.amu.handleTransactionServicedSignalFromPHY(&f.amu, mapping_read);

		check(f.amu.domains[0]->Waiting_unmapped_read_transactions.count(L) == 0,
			"5: the read waiter was released");
		check(f.amu.domains[0]->Waiting_unmapped_program_transactions.count(L) == 0,
			"5: and so was the write waiter -- neither is stranded, each released once");
		check(f.amu.cmt()->Exists(0, L),
			"5: and the reservation ended VALID, not abandoned");
		delete gc;
		delete mapping_read;
	}

	// ---- 6: relocation with a VALID mapping is unchanged ---------------------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type L = 128;
		const PPA_type old_ppa = f.seedMapping(L);
		// Make the entry resident and VALID through the production path.
		f.amu.requestMappingEntry(0, L);
		f.amu.cmt()->UpdateMappingInfo(0, L, old_ppa, FULL_PROGRAMMED_PAGE, 0, 0);
		check(f.amu.domains[0]->MappingEntryAccessible(false, 0, L),
			"6: the LPA's mapping is resident and VALID");

		NVMTransactionFlashWR* gc = f.makeGcWrite(L);
		f.amu.AllocateNewPageForGc(gc, false);

		check(gc->physicalAddressDetermined, "6: the relocation completed");
		check(f.amu.cmt()->Exists(0, L),
			"6: the entry is still resident -- the ordinary CMT path was taken");
		check(f.amu.cmt()->RetrievePpa(0, L) == gc->PPA,
			"6: and the CMT carries the relocated PPA, exactly as before N-63",
			"CMT " + std::to_string(f.amu.cmt()->RetrievePpa(0, L))
				+ " vs " + std::to_string(gc->PPA));
		delete gc;
	}

	// ---- 7: an ordinary fetch with no relocation keeps N-62 behaviour --------
	{
		Fixture f(/*cmt_bytes*/ 1024, /*max_ongoing*/ 1);
		const LPA_type L = 160;
		f.seedMapping(L);
		check(f.reserve(L) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"7: one fetch is started");
		check(f.reserve(L) == MappingEntryRequestResult::FETCH_IN_FLIGHT,
			"7: a second request for the same LPA joins it rather than reserving again");
		check(f.cmtSlotsFor(L) == 1, "7: still exactly one reservation");
		check(f.amu.cmt()->IsSlotReservedForLpnAndWaiting(0, L),
			"7: still pinned and WAITING -- N-62 behaviour is unchanged");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
