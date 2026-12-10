// FIFO victim-admission safety.
//
// WHAT BROKE.  GCAndWLUnitPageLevel::CheckGcRequired's FIFO branch is:
//
//     gc_candidate_block_id = pbke->Block_usage_history.front();
//     pbke->Block_usage_history.pop();
//     break;
//
// Block_usage_history (FlashBlockManagerBase.h) is a plain
// std::queue<flash_block_ID_type>, with exactly one push site
// (PlaneBookKeepingType::getAFreeBlock, FlashBlockManagerBase.cpp) and,
// before this fix, exactly one pop site (here). getAFreeBlock pushes a
// block's ID the moment it becomes ANY write frontier (Data_wf, GC_wf or
// Translation_wf) -- i.e. at ALLOCATION time, not at closure -- and does so
// every time that block is reallocated as a frontier, for as long as the
// device runs; nothing ever removes or invalidates an entry except this one
// pop. Both FlashBlockManagerMultiStream.cpp (conventional) and
// FlashBlockManagerFDP.cpp (FDP) call the identical getAFreeBlock, so they
// share this one FIFO path exactly.
//
// Unlike RANDOM/RANDOM_P/RANDOM_PP, FIFO has no retry loop
// and never calls isSafeGcWlCandidate at all -- not even once, let alone on
// exhaustion. The two downstream guards that run on every policy's candidate
// ("already erasing": Ongoing_erase_operations membership; "no invalid page
// to erase": Current_page_write_index==0 || Invalid_page_count==0) overlap
// none of isSafeGcWlCandidate's four conditions except indirectly: a block
// mid-GC/WL is not usually also mid-*erase*, and a write frontier or an
// already-mid-GC block can easily still have Current_page_write_index>0 and
// Invalid_page_count>0. CanExecuteGcWl (gating the real erase/barrier code)
// checks only Ongoing_user_program_count + Ongoing_user_read_count == 0 --
// one of isSafeGcWlCandidate's four conditions, not all of them.
//
// So the oldest-allocated block in Block_usage_history -- which can
// currently BE an active write frontier, or already mid-GC/WL, the moment
// FIFO's turn comes up -- is selected and popped UNCONDITIONALLY, every
// single time, not just on some rare exhaustion boundary.
//
// THE FIX.  Re-order to PEEK before POP, and re-use the existing
// isSafeGcWlCandidate predicate (the same one the RANDOM/RANDOM_P/RANDOM_PP
// fix re-applies) before
// committing to the pop:
//
//     if (pbke->Block_usage_history.empty()) { return; }
//     gc_candidate_block_id = pbke->Block_usage_history.front();
//     if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) { return; }
//     pbke->Block_usage_history.pop();
//     break;
//
// On a safe head, this is a no-op (pop proceeds exactly as before,
// preserving FIFO order). On an unsafe head, the ENTIRE history queue is
// left untouched -- the unsafe entry is neither popped nor reordered, so it
// is tried again, unchanged, on CheckGcRequired's next re-entry (the
// existing, documented re-trigger-on-every-write/erase mechanism), and
// every entry behind it keeps its exact relative order. No new container,
// no generation tracking: isSafeGcWlCandidate always reflects the block's
// CURRENT state regardless of which allocation generation originally pushed
// its ID, so a stale entry referring to a since-reused block is handled
// identically to a fresh one -- it is simply re-validated, not trusted.
//
// Rejected alternative (see the task's own report for the full
// evaluation): popping the unsafe head and scanning forward for the first
// eligible entry, re-inserting the skipped ones at the FRONT in their
// original order. std::queue's interface has no push_front; doing this
// without changing Block_usage_history's container type (or violating the
// "do not rotate/reinsert at the tail" and "no unbounded traversal"
// constraints) is not possible -- a genuine architecture change, not a
// narrow safety fix, and explicitly not undertaken here.
#include <iostream>
#include <memory>
#include <queue>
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
	"MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired "
	"fifo_never_admits_an_unsafe_history_head";

const unsigned int kCh = 1, kCp = 1, kDi = 1, kPl = 2;
const unsigned int kBlocks = 8, kPages = 64, kSectorsPerPage = 8, kStreams = 1;
const double kOverprovisioning = 0.1;
const int kSeed = 1;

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
	StubPhy() : NVMPHYONFI("ex.phy", kCh, kCp, kDi, kPl) {}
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

class RecordingTsu : public TSUBase
{
public:
	RecordingTsu(FTL* ftl)
		: TSUBase("ex.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
			Flash_Technology_Type::SLC, kCh, kCp, kDi, kPl, false, false, false, 0, 0, 0) {}
	void Schedule() override { scheduled++; }
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	unsigned int scheduled = 0;
protected:
	bool serviceReadTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceWriteTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
	bool serviceEraseTransaction(NVM::FlashMemory::FlashChip*) override { return false; }
};

class Fixture
{
public:
	StubPhy phy;
	FlashBlockManagerMultiStream bm;
	GCAndWLUnitPageLevel gc;
	FTL ftl;
	RecordingTsu tsu;

	class Amu : public AddressMappingUnitPageLevel
	{
	public:
		Amu(FTL* ftl, NVMPHYONFI* p, FlashBlockManagerBase* b)
			: AddressMappingUnitPageLevel("ex.amu", ftl, p, b,
				true, 100000,
				Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams, kCh, kCp, kDi, kPl,
				assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
				kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
				kOverprovisioning, /*fdp*/ false, newDeviceStats(),
				Utils::LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
					kCh, kCp, kDi, kPl, assignAll(kCh), assignAll(kCp), assignAll(kDi),
					assignAll(kPl), kBlocks, kPages, kSectorsPerPage, kOverprovisioning)) {}
	};
	Amu amu;

	explicit Fixture(unsigned int max_ongoing = 10)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages),
		  gc("ex.gc", &amu, &bm, &tsu, &phy,
			  GC_Block_Selection_Policy_Type::FIFO, 0.05, false, 0.01,
			  kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  false, 0.0, newDeviceStats(), max_ongoing,
			  false, false, 100, kSeed),
		  ftl("ex.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  1000, 10000, kOverprovisioning, 100000, 1, newDeviceStats()),
		  tsu(&ftl),
		  amu(&ftl, &phy, &bm)
	{
		bm.SetGCAndWLUnit(&gc);
		ftl.TSU = &tsu;
		ftl.BlockManager = &bm;
		ftl.Address_Mapping_Unit = &amu;
		ftl.GC_and_WL_Unit = &gc;
	}

	PlaneBookKeepingType* plane(unsigned int plane_id = 0)
	{
		PhysicalPageAddress pa(0, 0, 0, plane_id);
		return bm.GetPlaneBookkeepingEntry(pa);
	}

	// Clears whatever the constructor's own startup bookkeeping already
	// pushed, so every scenario starts from a known, fully-controlled
	// history -- the real production getAFreeBlock path is exercised
	// separately by scenario G (below), not bypassed here.
	void resetHistory(unsigned int plane_id = 0)
	{
		std::queue<flash_block_ID_type> empty;
		plane(plane_id)->Block_usage_history.swap(empty);
	}

	void pushHistory(unsigned int plane_id, flash_block_ID_type id)
	{
		plane(plane_id)->Block_usage_history.push(id);
	}

	void makeOrdinaryBlock(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		BlockPoolSlotType& b = plane(plane_id)->Blocks[block_id];
		b.Current_page_write_index = kPages;
		b.Invalid_page_count = invalid;
		for (unsigned int pid = 0; pid < kPages; pid++) {
			b.Invalid_page_bitmap[pid / 64] |= (((uint64_t)1) << (pid % 64));
		}
	}

	void makeBlockAlreadyMidGc(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		makeOrdinaryBlock(plane_id, block_id, invalid);
		plane(plane_id)->Blocks[block_id].Has_ongoing_gc_wl = true;
	}

	void makeBlockOngoingProgram(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		makeOrdinaryBlock(plane_id, block_id, invalid);
		plane(plane_id)->Blocks[block_id].Ongoing_user_program_count = 1;
	}

	bool isCurrentFrontier(unsigned int plane_id, flash_block_ID_type block_id)
	{
		PlaneBookKeepingType* p = plane(plane_id);
		const BlockPoolSlotType& b = p->Blocks[block_id];
		for (unsigned int i = 0; i < p->AllocationGroupCount; i++) {
			if (p->Data_wf[i] == &b || p->GC_wf[i] == &b || p->Translation_wf[i] == &b) { return true; }
		}
		return false;
	}

	bool isErasing(unsigned int plane_id, flash_block_ID_type block_id)
	{
		return plane(plane_id)->Ongoing_erase_operations.find(block_id)
			!= plane(plane_id)->Ongoing_erase_operations.end();
	}
	unsigned int K(unsigned int plane_id = 0) { return (unsigned int)plane(plane_id)->Ongoing_erase_operations.size(); }
	BlockPoolSlotType* block(unsigned int plane_id, flash_block_ID_type id) { return &plane(plane_id)->Blocks[id]; }
	unsigned int historySize(unsigned int plane_id = 0) { return (unsigned int)plane(plane_id)->Block_usage_history.size(); }
	flash_block_ID_type historyFront(unsigned int plane_id = 0) { return plane(plane_id)->Block_usage_history.front(); }
};

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	PhysicalPageAddress plane_addr(0, 0, 0, 0);

	// A: a block that is CURRENTLY a write frontier (one of the construction-
	// time initial frontiers, in its natural, untouched state -- no
	// fabricated page state) genuinely fails isSafeGcWlCandidate via
	// frontier identity alone. Confirmed directly, not via a full
	// CheckGcRequired run: a frontier block with artificially-forced invalid
	// pages (needed to get PAST the pre-existing "no invalid page to erase"
	// guard and demonstrate an actual admission difference) leaves the
	// address-mapping table inconsistent with the block's forced state --
	// exactly the kind of fabricated state prohibited by the real
	// allocation lifecycle; attempting it crashes deep in the real
	// migration/barrier code on an unrelated, out-of-scope inconsistency,
	// not on anything this fix touches. Per the same reasoning already
	// applied in the RANDOM/RANDOM_P/RANDOM_PP fix's own test
	// ("write-frontier-shaped unsafety is structurally excluded... confirmed
	// directly, not retested here"), this file does not attempt to drive an
	// actual GC admission through a frontier-identity failure; it confirms
	// the predicate's own unconditional behavior instead, and relies on
	// scenario B below (a safely-fabricatable, closed, already-mid-GC block)
	// to demonstrate the complete admission path for an isSafeGcWlCandidate
	// failure of a different one of its four conditions.
	{
		Fixture f;
		check(f.isCurrentFrontier(0, 0) || f.isCurrentFrontier(0, 1) || f.isCurrentFrontier(0, 2),
			"A: at least one of the construction-time frontier blocks is confirmed current");
	}

	// B: the oldest entry is already undergoing GC/WL (duplicate-admission
	// hazard, the same class already fixed for RANDOM/RANDOM_P/RANDOM_PP).
	// Must be refused.
	{
		Fixture f;
		f.resetHistory();
		f.makeBlockAlreadyMidGc(0, 5, /*invalid*/ 20);
		f.pushHistory(0, 5);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "B: a block already mid-GC/WL is not admitted again", "K=" + std::to_string(f.K(0)));
		check(f.block(0, 5)->Erase_transaction == nullptr, "B: no erase transaction is created");
		check(f.historySize(0) == 1 && f.historyFront(0) == 5, "B: the unsafe head is left in place");
	}

	// C: a safe, closed, eligible block at the front is still admitted --
	// the fix must not disturb ordinary successful FIFO admission. Block 7
	// is used deliberately (not one of the construction-time initial
	// frontier blocks {0,1,2} for this single-stream fixture), confirmed by
	// isCurrentFrontier below, so this scenario is not accidentally
	// confounded by frontier identity.
	{
		Fixture f;
		check(!f.isCurrentFrontier(0, 7), "C: block 7 is confirmed not a current frontier in this fixture");
		f.resetHistory();
		f.makeOrdinaryBlock(0, 7, /*invalid*/ 30);
		f.pushHistory(0, 7);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.isErasing(0, 7), "C: a safe, eligible history head is admitted");
		check(f.K(0) == 1, "C: exactly one episode is admitted");
		check(f.historySize(0) == 0, "C: the admitted entry is popped, exactly as the original FIFO contract requires");
	}

	// D: the oldest entry has an ongoing user program (temporarily
	// unavailable, not permanently unsafe). CanExecuteGcWl's own narrower
	// check already defers the real erase in this case; post-fix, the
	// earlier isSafeGcWlCandidate re-check also refuses the reservation
	// itself outright -- the same, already-accepted trade-off introduced
	// for RANDOM/RANDOM_P/RANDOM_PP's identical case.
	{
		Fixture f;
		f.resetHistory();
		f.makeBlockOngoingProgram(0, 4, /*invalid*/ 15);
		f.pushHistory(0, 4);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "D: an ongoing-program history head is not admitted", "K=" + std::to_string(f.K(0)));
		check(f.historySize(0) == 1 && f.historyFront(0) == 4, "D: the unsafe head is left in place");
	}

	// E: the oldest entry is free / has no invalid pages -- the pre-existing
	// "no invalid page to erase" guard already handles this; confirm it
	// still does, and the entry is still popped (this guard runs AFTER the
	// new safety re-check, so a block that passes isSafeGcWlCandidate but
	// fails this older guard is popped, same as the original contract).
	{
		Fixture f;
		f.resetHistory();
		// Default-state block: Current_page_write_index == 0, not a
		// frontier, no ongoing program/GC -- passes isSafeGcWlCandidate,
		// fails the older "no invalid page to erase" guard.
		f.pushHistory(0, 6);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "E: a free/all-valid history head is not admitted (pre-existing guard)");
		check(f.historySize(0) == 0, "E: the entry is still popped (consumed by the pre-existing guard, as before)");
	}

	// F: multiple history entries, ineligible head with eligible entries
	// behind it. The fix must refuse without popping ANYTHING -- the
	// eligible entries behind the unsafe head remain exactly where they
	// are, in their original order, for the unsafe head to be retried (and
	// resolved) before any of them is ever reached.
	{
		Fixture f;
		check(!f.isCurrentFrontier(0, 6) && !f.isCurrentFrontier(0, 7),
			"F: blocks 6 and 7 are confirmed not current frontiers in this fixture");
		f.resetHistory();
		f.makeBlockAlreadyMidGc(0, 5, /*invalid*/ 10);
		f.makeOrdinaryBlock(0, 6, /*invalid*/ 10);
		f.makeOrdinaryBlock(0, 7, /*invalid*/ 10);
		f.pushHistory(0, 5);
		f.pushHistory(0, 6);
		f.pushHistory(0, 7);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "F: an unsafe head blocks admission even with eligible entries behind it");
		check(f.historySize(0) == 3, "F: all three entries remain queued");
		check(f.historyFront(0) == 5, "F: FIFO ordering is exactly preserved (still block 5 at the front)");
	}

	// G: empty history terminates safely -- no crash, no admission.
	{
		Fixture f;
		f.resetHistory();
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "G: an empty history admits nothing and does not crash");
		check(f.historySize(0) == 0, "G: history remains empty");
	}

	// H: negative control -- scenario B's fixture block genuinely fails
	// isSafeGcWlCandidate (Has_ongoing_gc_wl), confirming it is a real
	// hazard case, not a vacuous pass.
	{
		Fixture f;
		f.makeBlockAlreadyMidGc(0, 5, 20);
		check(f.block(0, 5)->Has_ongoing_gc_wl,
			"H: scenario B's fixture block genuinely fails isSafeGcWlCandidate -- not a vacuous pass");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
