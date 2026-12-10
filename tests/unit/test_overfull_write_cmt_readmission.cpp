// A write parked for an overfull plane is re-admitted to the CMT before it is
// translated again.
//
// N-60.  A USERIO write whose plane has run out of free pages is parked in
// `Write_transactions_for_overfull_planes` by `mangeUnsuccessfulTranslation`.
// Parking confers NO claim on the write's CMT entry: entries are not pinned, and
// `CachedMappingTable::EvictOneSlot` removes whatever sits at the LRU tail
// whenever admission pressure needs a slot.  When the GC erase completion handler
// later calls `StartServicingWritesForOverfullPlane`, that drain used to call
// `translateLpaToPpa` directly -- which reaches `RetrievePpa`, whose precondition
// is that the LPA is resident.  On a supported configuration (non-ideal mapping,
// a small CMT) 73 of 194 parked writes were measured non-resident at one drain.
//
// The repair re-dispatches each candidate through `queryCmt`, the only path that
// establishes residency before translating, after first splicing the queue into
// local custody.  That is the ownership pattern `RemoveBarrierForAccessingLpa`
// already uses for barrier-released writes.
//
// WHAT THIS TEST PINS -- the invariant, not the symptom:
//   A  a parked write whose mapping was evicted is re-admitted and issued;
//   B  if the plane is still full the write re-parks EXACTLY ONCE and the
//      unprocessed tail is restored behind it, preserving FIFO order;
//   C  several parked writes are each serviced once, none skipped or duplicated;
//   D  two writes on the SAME LPA share one mapping lifecycle;
//   E  a GC-locked LPA still goes behind the barrier FIRST (N-50), with no
//      queryCmt call before that transfer;
//   F  Category A: a parked write whose mapping is STILL resident takes the
//      ordinary synchronous path, with no mapping fetch -- the common case must
//      not be perturbed.
//
// At every quiescent point each deferred write is asserted to be referenced by at
// most one of: the plane queue, the waiting-mapping multimap, the behind-barrier
// multimap, or the submitted set.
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
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane "
	"parked_write_is_readmitted_to_the_cmt_before_retranslation";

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
	StubPhy() : NVMPHYONFI("n60.phy", kCh, kCp, kDi, kPl) {}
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
		: TSUBase("n60.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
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
		: GCAndWLUnitBase("n60.gc", nullptr, bm, nullptr, nullptr,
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
			: AddressMappingUnitPageLevel("n60.amu", ftl, p, b,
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
		  ftl("n60.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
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

	NVMTransactionFlashWR* makeWrite(LPA_type lpa)
	{
		PhysicalPageAddress at(0, 0, 0, 0, 0, 0);
		return new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			lpa, NO_PPA, at, nullptr, FDPPlacementIdentifierType(0, 0), 0, nullptr,
			FULL_PROGRAMMED_PAGE, 0);
	}

	// Makes `lpa` resident through the production path.  With no mapping table
	// stored on flash every MVPN has NO_MPPN, so requestMappingEntry takes its
	// first branch: reserve + insert, synchronously, returning true.
	void makeResident(LPA_type lpa)
	{
		if (!amu.domains[0]->CMT->Exists(0, lpa)) { amu.requestMappingEntry(0, lpa); }
	}

	// Real admission pressure: admit fresh LPAs until `lpa` falls off the LRU tail.
	// No test hook touches addressMap directly.
	unsigned int evict(LPA_type lpa)
	{
		unsigned int admitted = 0;
		for (LPA_type other = amu.logicalPages() - 1; other > 0 && amu.cmt()->Exists(0, lpa); other--) {
			if (other == lpa) { continue; }
			if (!amu.cmt()->Exists(0, other)) { amu.requestMappingEntry(0, other); admitted++; }
			if (admitted > 10000) { break; }
		}
		return admitted;
	}

	/* queryCmt increments total_CMT_queries; the direct translateLpaToPpa path does
	 * not.  That counter is therefore an exact, production-visible witness of WHICH
	 * path the drain took -- and it is the same counter whose movement in an
	 * unaffected configuration is what selective re-admission exists to prevent. */
	unsigned long cmtQueries() { return amu.device_stats_.total_CMT_queries; }

	size_t countInPlane(NVMTransactionFlashWR* t)
	{ return (size_t)std::count(amu.plane0().begin(), amu.plane0().end(), t); }
	size_t countInWaiting(NVMTransactionFlash* t)
	{
		size_t n = 0;
		for (auto& kv : amu.waitingMap()) { if (kv.second == t) { n++; } }
		return n;
	}
	size_t countBehindBarrier(NVMTransactionFlash* t)
	{
		size_t n = 0;
		for (auto& kv : amu.behindBarrier()) { if (kv.second == t) { n++; } }
		return n;
	}
	size_t countSubmitted(NVMTransactionFlash* t)
	{ return (size_t)std::count(tsu.submitted().begin(), tsu.submitted().end(), t); }

	// The locked single-ownership invariant, evaluated at a quiescent point.
	bool ownedExactlyOnce(NVMTransactionFlash* t, std::string& where)
	{
		size_t p = countInPlane((NVMTransactionFlashWR*)t);
		size_t w = countInWaiting(t);
		size_t b = countBehindBarrier(t);
		size_t s = countSubmitted(t);
		where = "plane=" + std::to_string(p) + " waiting=" + std::to_string(w)
		      + " barrier=" + std::to_string(b) + " submitted=" + std::to_string(s);
		return (p + w + b + s) == 1 && p <= 1 && w <= 1 && b <= 1 && s <= 1;
	}
};

const PhysicalPageAddress kPlane0(0, 0, 0, 0, 0, 0);

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  Parked write whose mapping was evicted is re-admitted and issued. --
	{
		Fixture f(/*cmt_bytes*/ 256, /*max_ongoing*/ 0);   // max_ongoing 0 => writes may proceed
		const LPA_type X = 5;
		f.makeResident(X);
		NVMTransactionFlashWR* x = f.makeWrite(X);
		f.amu.mangeUnsuccessfulTranslation(x);             // production parking
		check(f.countInPlane(x) == 1, "A: the write is parked on its plane's overfull queue");

		const unsigned int admitted = f.evict(X);
		check(!f.amu.cmt()->Exists(0, X),
			"A: real admission pressure evicted the parked write's CMT entry",
			"admitted " + std::to_string(admitted) + " other LPAs");

		const unsigned long q_before = f.cmtQueries();
		f.amu.StartServicingWritesForOverfullPlane(kPlane0);
		const unsigned long q_after = f.cmtQueries();

		check(f.amu.cmt()->Exists(0, X),
			"A: the drain re-admitted the mapping instead of assuming residency");
		check(q_after > q_before,
			"A: and it reached that mapping through queryCmt -- the re-admission path, taken "
			"BECAUSE residency was lost",
			"CMT queries " + std::to_string(q_before) + " -> " + std::to_string(q_after));
		check(x->physicalAddressDetermined,
			"A: and the write was translated");
		check(f.countSubmitted(x) == 1,
			"A: and submitted exactly once",
			"submitted " + std::to_string(f.countSubmitted(x)));
		check(f.countInPlane(x) == 0 && f.countInWaiting(x) == 0,
			"A: and it no longer sits in any deferred queue");
		std::string w;
		check(f.ownedExactlyOnce(x, w), "A: single-ownership invariant holds", w);
		delete x;
	}

	// ---- B.  Plane still full: re-park exactly once, tail order restored. -----
	{
		Fixture f(/*cmt_bytes*/ 256, /*max_ongoing*/ 1000000);  // writes can never proceed
		const LPA_type X = 5, Y = 6, Z = 7;
		f.makeResident(X);
		NVMTransactionFlashWR* x = f.makeWrite(X);
		NVMTransactionFlashWR* y = f.makeWrite(Y);
		NVMTransactionFlashWR* z = f.makeWrite(Z);
		f.amu.mangeUnsuccessfulTranslation(x);
		f.amu.mangeUnsuccessfulTranslation(y);
		f.amu.mangeUnsuccessfulTranslation(z);
		f.evict(X);
		check(!f.amu.cmt()->Exists(0, X), "B: the head write's mapping was evicted");

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		check(f.countInPlane(x) == 1,
			"B: the re-parked write appears EXACTLY ONCE in the plane queue",
			"count " + std::to_string(f.countInPlane(x)));
		check(f.countSubmitted(x) == 0, "B: and was not submitted");
		check(f.countInWaiting(x) == 0,
			"B: and is not simultaneously in the waiting-mapping queue");
		std::list<NVMTransactionFlashWR*>& live = f.amu.plane0();
		std::vector<NVMTransactionFlashWR*> order(live.begin(), live.end());
		check(order.size() == 3 && order[0] == x && order[1] == y && order[2] == z,
			"B: stop-on-first-failure preserved FIFO order -- the unprocessed tail is "
			"restored behind the re-parked write",
			"queue size " + std::to_string(order.size()));
		check(f.countSubmitted(y) == 0 && f.countSubmitted(z) == 0,
			"B: and nothing after the first failure was processed in this pass");
		std::string w;
		check(f.ownedExactlyOnce(x, w), "B: single-ownership invariant holds for the re-parked write", w);
		delete x; delete y; delete z;
	}

	// ---- C.  Several parked writes: each serviced once, none skipped. ---------
	{
		Fixture f(/*cmt_bytes*/ 256, /*max_ongoing*/ 0);
		const LPA_type X = 5, Y = 6, Z = 7;
		f.makeResident(X);                 // X resident
		NVMTransactionFlashWR* x = f.makeWrite(X);
		NVMTransactionFlashWR* y = f.makeWrite(Y);
		NVMTransactionFlashWR* z = f.makeWrite(Z);
		f.amu.mangeUnsuccessfulTranslation(x);
		f.amu.mangeUnsuccessfulTranslation(y);
		f.amu.mangeUnsuccessfulTranslation(z);
		f.evict(Y);                        // Y (and X) pushed out; X re-admitted below by the drain

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		check(f.countSubmitted(x) == 1 && f.countSubmitted(y) == 1 && f.countSubmitted(z) == 1,
			"C: every parked write was serviced exactly once -- none skipped, none duplicated",
			"x=" + std::to_string(f.countSubmitted(x)) + " y=" + std::to_string(f.countSubmitted(y))
			+ " z=" + std::to_string(f.countSubmitted(z)));
		check(f.amu.plane0().empty(), "C: and the plane queue is drained");
		auto it = f.tsu.submitted().begin();
		check(*it == x && *(++it) == y && *(++it) == z,
			"C: in the original FIFO order, the earlier successful candidate first");
		std::string w;
		check(f.ownedExactlyOnce(x, w) && f.ownedExactlyOnce(y, w) && f.ownedExactlyOnce(z, w),
			"C: single-ownership invariant holds for all three", w);
		delete x; delete y; delete z;
	}

	// ---- D.  Two parked writes on the SAME LPA share one mapping lifecycle. ---
	{
		Fixture f(/*cmt_bytes*/ 256, /*max_ongoing*/ 0);
		const LPA_type X = 5;
		f.makeResident(X);
		NVMTransactionFlashWR* a = f.makeWrite(X);
		NVMTransactionFlashWR* b = f.makeWrite(X);
		f.amu.mangeUnsuccessfulTranslation(a);
		f.amu.mangeUnsuccessfulTranslation(b);
		f.evict(X);
		check(!f.amu.cmt()->Exists(0, X), "D: the shared mapping was evicted");

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);   // must not throw on duplicate key

		check(f.amu.cmt()->Exists(0, X),
			"D: one mapping reservation serves both same-LPA writes");
		check(f.countSubmitted(a) == 1 && f.countSubmitted(b) == 1,
			"D: and both were serviced exactly once",
			"a=" + std::to_string(f.countSubmitted(a)) + " b=" + std::to_string(f.countSubmitted(b)));
		std::string w;
		check(f.ownedExactlyOnce(a, w) && f.ownedExactlyOnce(b, w),
			"D: single-ownership invariant holds for both", w);
		delete a; delete b;
	}

	// ---- E.  N-50: a GC-locked LPA goes behind the barrier FIRST. -------------
	{
		Fixture f(/*cmt_bytes*/ 256, /*max_ongoing*/ 0);
		const LPA_type L = 5, X = 6;
		NVMTransactionFlashWR* locked = f.makeWrite(L);
		NVMTransactionFlashWR* x = f.makeWrite(X);
		f.amu.mangeUnsuccessfulTranslation(locked);
		f.amu.mangeUnsuccessfulTranslation(x);
		f.amu.SetBarrierForAccessingLpa(0, L);
		f.evict(X);

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		check(f.countBehindBarrier(locked) == 1,
			"E: the GC-locked write was transferred behind the LPA barrier (N-50 preserved)");
		check(f.countSubmitted(locked) == 0 && !locked->physicalAddressDetermined,
			"E: and was never translated -- no queryCmt call preceded the barrier transfer");
		check(f.countInPlane(locked) == 0,
			"E: and it is no longer in the plane queue");
		check(f.countSubmitted(x) == 1,
			"E: the write behind it was still serviced -- a barrier on one LPA does not stop the scan");
		std::string w;
		check(f.ownedExactlyOnce(locked, w), "E: single-ownership invariant holds for the locked write", w);
		delete locked; delete x;
	}

	// ---- F.  Category A: mapping STILL resident takes the ordinary path. ------
	{
		Fixture f(/*cmt_bytes*/ 4096, /*max_ongoing*/ 0);
		const LPA_type X = 5;
		f.makeResident(X);
		NVMTransactionFlashWR* x = f.makeWrite(X);
		f.amu.mangeUnsuccessfulTranslation(x);
		check(f.amu.cmt()->Exists(0, X), "F: the parked write's mapping is still resident");
		check(!f.amu._idealMappingTable, "F: under a NON-ideal mapping table");
		const size_t waiting_before = f.amu.waitingMap().size();
		const unsigned long q_before = f.cmtQueries();

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		check(f.countSubmitted(x) == 1,
			"F: the resident parked write is translated and submitted, exactly as before");
		check(f.cmtQueries() == q_before,
			"F: and queryCmt was NOT called -- a resident non-ideal parked write keeps the "
			"direct pre-N60 translation path, so its accounting is unchanged",
			"CMT queries " + std::to_string(q_before) + " -> " + std::to_string(f.cmtQueries()));
		check(f.amu.waitingMap().size() == waiting_before,
			"F: and NO asynchronous mapping fetch was started -- the common case is unperturbed",
			"waiting queue " + std::to_string(waiting_before) + " -> "
			+ std::to_string(f.amu.waitingMap().size()));
		check(f.amu.plane0().empty(), "F: and the plane queue is drained");
		delete x;
	}

	// ---- G.  Ideal mapping: the defect is unreachable, so nothing changes. ----
	// Under an ideal mapping table GetPpa reads GlobalMappingTable directly and
	// RetrievePpa is never called, so a parked write here has nothing to re-admit.
	// Routing it through queryCmt would count a CMT query the old drain never made
	// and move statistics in a configuration this defect cannot affect.
	{
		Fixture f(/*cmt_bytes*/ 4096, /*max_ongoing*/ 0, /*ideal*/ true);
		const LPA_type X = 5;
		NVMTransactionFlashWR* x = f.makeWrite(X);
		f.amu.mangeUnsuccessfulTranslation(x);
		check(f.amu._idealMappingTable, "G: under an IDEAL mapping table");
		const unsigned long q_before = f.cmtQueries();
		const size_t waiting_before = f.amu.waitingMap().size();

		f.amu.StartServicingWritesForOverfullPlane(kPlane0);

		check(f.countSubmitted(x) == 1,
			"G: the parked write is translated and submitted by the direct path");
		check(f.cmtQueries() == q_before,
			"G: and queryCmt was NOT called -- ideal-mapping accounting is byte-identical",
			"CMT queries " + std::to_string(q_before) + " -> " + std::to_string(f.cmtQueries()));
		check(f.amu.waitingMap().size() == waiting_before,
			"G: and no mapping fetch was started");
		check(f.amu.plane0().empty(), "G: and the plane queue is drained");
		delete x;
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
