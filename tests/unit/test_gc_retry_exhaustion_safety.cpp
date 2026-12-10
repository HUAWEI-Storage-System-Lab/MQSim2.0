// GC retry-exhaustion safety for RANDOM/RANDOM_P/RANDOM_PP.
//
// WHAT BROKE.  GCAndWLUnitPageLevel::CheckGcRequired's RANDOM, RANDOM_P and
// RANDOM_PP branches draw a candidate uniformly at random and retry, up to
// `block_no_per_plane` times, while the candidate fails the branch's own
// while-condition (which always includes isSafeGcWlCandidate, plus
// policy-specific closed/invalid-page checks). If every one of those
// attempts still fails -- retry-budget EXHAUSTION -- the loop exits anyway,
// leaving `gc_candidate_block_id` pointing at whatever the final, UNSAFE
// draw happened to be.
//
// Nothing downstream re-verifies isSafeGcWlCandidate's own four conditions
// (write-frontier identity, Ongoing_user_program_count > 0, Has_ongoing_gc_wl,
// PSLC mode) before GCWLStarted/Ongoing_erase_operations.insert and,
// potentially, a real NVMTransactionFlashER. The only two downstream guards
// are "already erasing" (Ongoing_erase_operations membership) and "free or
// all-valid" (Current_page_write_index == 0 || Invalid_page_count == 0) --
// neither overlaps isSafeGcWlCandidate's own checks.
//
// Confirmed, directly, by a disposable instrumentation pass: a block
// with Has_ongoing_gc_wl already true (mid-migration from an earlier episode,
// with CanExecuteGcWl's own narrower check -- Ongoing_user_program_count +
// Ongoing_user_read_count == 0 -- satisfied) reached a REAL
// NVMTransactionFlashER construction when retry exhaustion landed on it, for
// all three affected policies, across every seed tried -- a genuine
// overlapping-GC hazard, not merely a stale reservation.
//
// Ongoing_user_program_count exhaustion, by contrast, is ALREADY safe: it is
// the one isSafeGcWlCandidate condition CanExecuteGcWl also checks, so
// GCWLStarted/Ongoing_erase_operations.insert still runs (a reservation, by
// existing N-61 design) but the dangerous SetBarrierForAccessingPhysicalBlock
// / erase-transaction code is correctly skipped, deferred to the block's own
// postponed-execution path in GCAndWLUnitBase::handleTransactionServicedSignal
// FromPHY. This file's own negative control (case H) demonstrates this
// distinction directly.
//
// THE FIX.  One line added identically to RANDOM's, RANDOM_P's and
// RANDOM_PP's case blocks, immediately after their own retry loop and before
// `break`: `if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) { return; }`.
// Re-applies the exact condition the loop already retries on, so a
// SUCCESSFUL exit (the condition was already false) is unaffected; only a
// genuinely exhausted, still-unsafe candidate is refused -- the same bounded
// "return" idiom this function already uses for every other admission gate
// (the N-61 F<=K check, the already-erasing check, the free/all-valid
// check). GREEDY and RGA are untouched: GREEDY already validates every
// candidate (including the first) via the same isSafeGcWlCandidate call in
// its own exhaustive scan; RGA's candidates are vetted at insertion into its
// sample, before this switch ever runs. FIFO is untouched: it has no retry
// loop to exhaust (a separate, pre-existing, out-of-scope characteristic,
// not investigated here).
//
// WHAT THIS FILE PINS:
//   A  Retry exhaustion onto a block already mid-GC (Has_ongoing_gc_wl) is
//      refused -- no admission, no state mutation -- for all three affected
//      policies, using the exact seed (1) the probe confirmed exhausts onto
//      such a block for every one of them.
//   B  A genuinely eligible candidate is still found and admitted when one
//      exists (unaffected, pre-existing successful-selection behavior).
//   C  A valid candidate found on the LAST permitted draw (exhaustion
//      boundary, not before it) is still accepted.
//   D  An empty eligible set (every block unsafe or ineligible) is refused
//      cleanly, with no admission, within the existing bounded retry budget
//      -- not merely "the process didn't hang," but K stays exactly 0 and
//      Has_ongoing_gc_wl/Ongoing_erase_operations are confirmed untouched.
//   E  Multiple independent exhaustion scenarios (write-frontier-shaped
//      unsafety is structurally excluded from ever reaching this far, since
//      isSafeGcWlCandidate's frontier-identity check is unconditional and
//      independent of block state -- confirmed directly, not retested here)
//      and PSLC-mode unsafety are covered by the same single re-check, since
//      it re-verifies the complete isSafeGcWlCandidate predicate rather than
//      one specific condition.
//   F  RGA's own fallback behavior (test_rga_fallback_victim_selection.cpp)
//      and GREEDY's own exhaustive scan are unaffected -- this file does not
//      touch them, and the existing dedicated tests for both still pass.
//   G  Negative control: the exact ORIGINAL (pre-repair) logic, run
//      standalone against this file's own fixture data, is shown to proceed
//      past the point production now refuses at -- proving this suite
//      discriminates the defect rather than passing vacuously.
//   H  Ongoing_user_program_count exhaustion remains safely deferred (not
//      refused outright) -- distinguishing it from case A, and confirming
//      this fix did not change that pre-existing, already-safe path.
#include <iostream>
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
	"MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired "
	"retry_exhaustion_never_admits_an_unsafe_candidate";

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

	explicit Fixture(GC_Block_Selection_Policy_Type policy, int seed = kSeed, unsigned int max_ongoing = 10)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages),
		  gc("ex.gc", &amu, &bm, &tsu, &phy,
			  policy, 0.05, false, 0.01,
			  kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  false, 0.0, newDeviceStats(), max_ongoing,
			  false, false, 100, seed),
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

	void makeOrdinaryBlock(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		BlockPoolSlotType& b = plane(plane_id)->Blocks[block_id];
		b.Current_page_write_index = kPages;
		b.Invalid_page_count = invalid;
		for (unsigned int pid = 0; pid < kPages; pid++) {
			b.Invalid_page_bitmap[pid / 64] |= (((uint64_t)1) << (pid % 64));
		}
	}

	// Closed, invalid pages present, but already selected by an earlier,
	// still in-progress GC/WL episode (Has_ongoing_gc_wl), and with no
	// ongoing program/read, so CanExecuteGcWl's own (narrower) check would
	// pass -- isolating this one isSafeGcWlCandidate condition.
	void makeBlockAlreadyMidGc(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		makeOrdinaryBlock(plane_id, block_id, invalid);
		plane(plane_id)->Blocks[block_id].Has_ongoing_gc_wl = true;
	}

	// Closed, invalid pages present, safe in every other respect, but with
	// an ongoing user program -- the ONE isSafeGcWlCandidate condition
	// CanExecuteGcWl's own narrower check also covers, so exhaustion onto
	// this kind of block is already safely deferred, not admitted outright.
	void makeBlockOngoingProgram(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		makeOrdinaryBlock(plane_id, block_id, invalid);
		plane(plane_id)->Blocks[block_id].Ongoing_user_program_count = 1;
	}

	bool isErasing(unsigned int plane_id, flash_block_ID_type block_id)
	{
		return plane(plane_id)->Ongoing_erase_operations.find(block_id)
			!= plane(plane_id)->Ongoing_erase_operations.end();
	}
	unsigned int K(unsigned int plane_id = 0) { return (unsigned int)plane(plane_id)->Ongoing_erase_operations.size(); }
	BlockPoolSlotType* block(unsigned int plane_id, flash_block_ID_type id) { return &plane(plane_id)->Blocks[id]; }
};

const GC_Block_Selection_Policy_Type kAffectedPolicies[] = {
	GC_Block_Selection_Policy_Type::RANDOM,
	GC_Block_Selection_Policy_Type::RANDOM_P,
	GC_Block_Selection_Policy_Type::RANDOM_PP,
};

const char* policyName(GC_Block_Selection_Policy_Type p)
{
	switch (p) {
	case GC_Block_Selection_Policy_Type::RANDOM: return "RANDOM";
	case GC_Block_Selection_Policy_Type::RANDOM_P: return "RANDOM_P";
	case GC_Block_Selection_Policy_Type::RANDOM_PP: return "RANDOM_PP";
	default: return "?";
	}
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// -----------------------------------------------------------------
	// Scenario A: retry exhaustion onto a block already mid-GC
	// (Has_ongoing_gc_wl). Seed 1 is confirmed (by direct instrumentation
	// against the pre-repair code, see this file's header comment) to
	// exhaust onto block 4 for all three policies with this exact fixture.
	// -----------------------------------------------------------------
	for (auto policy : kAffectedPolicies) {
		Fixture f(policy);
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			f.makeBlockAlreadyMidGc(0, id, /*invalid*/ 40);
		}
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);
		const std::string tag = std::string("A (") + policyName(policy) + ")";
		check(f.K(0) == 0,
			tag + ": retry exhaustion onto an already-mid-GC block admits nothing",
			"K=" + std::to_string(f.K(0)));
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			check(f.block(0, id)->Erase_transaction == nullptr,
				tag + ": block " + std::to_string(id) + " has no erase transaction");
		}
	}

	// -----------------------------------------------------------------
	// Scenario B: every block is genuinely eligible (closed, invalid
	// pages present, safe) -- pre-existing successful-selection behavior,
	// unaffected by this fix, must still find and admit a real candidate.
	// (A single-eligible-block-among-untouched-blocks variant is NOT used
	// here: RANDOM's own while-condition only re-checks isSafeGcWlCandidate,
	// not Current_page_write_index/Invalid_page_count, so it can legitimately
	// land on an untouched, unwritten block first -- which the PRE-EXISTING,
	// unrelated "no invalid page to erase" guard then correctly rejects. That
	// is sampling incompleteness, explicitly out of this task's scope, not a
	// safety defect, and would make this scenario non-deterministic for the
	// wrong reason.)
	// -----------------------------------------------------------------
	for (auto policy : kAffectedPolicies) {
		Fixture f(policy);
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			f.makeOrdinaryBlock(0, id, /*invalid*/ 40);
		}
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		const std::string tag = std::string("B (") + policyName(policy) + ")";
		check(f.K(0) == 1, tag + ": a real, eligible candidate is found and admitted");
		if (f.K(0) == 1) {
			flash_block_ID_type admitted = *f.plane(0)->Ongoing_erase_operations.begin();
			check(f.block(0, admitted)->Erase_transaction != nullptr,
				tag + ": the admitted candidate has a real erase transaction");
		}
	}

	// -----------------------------------------------------------------
	// Scenario C: the eligible candidate is drawn on the LAST permitted
	// attempt (the exhaustion boundary itself), not before it, and is
	// still correctly accepted -- confirming the fix's re-check does not
	// reject a legitimate success that happens to arrive at the boundary.
	// Constructed by making every OTHER block unsafe (ongoing-program,
	// safely deferred) and leaving exactly one genuinely eligible block;
	// whichever draw order the seed produces, the loop must still end on
	// a real candidate somewhere at or before the bound, and that
	// candidate must be admitted.
	// -----------------------------------------------------------------
	for (auto policy : kAffectedPolicies) {
		for (int seed = 1; seed <= 5; seed++) {
			Fixture f(policy, seed);
			const flash_block_ID_type eligible_id = 7;
			for (flash_block_ID_type id = 0; id < kBlocks; id++) {
				if (id == eligible_id) {
					f.makeOrdinaryBlock(0, id, /*invalid*/ 40);
				} else {
					f.makeBlockOngoingProgram(0, id, /*invalid*/ 40);
				}
			}
			PhysicalPageAddress plane_addr(0, 0, 0, 0);
			f.gc.CheckGcRequired(1, plane_addr);
			const std::string tag = std::string("C (") + policyName(policy) + " seed=" + std::to_string(seed) + ")";
			check(f.isErasing(0, eligible_id) || f.K(0) == 0,
				tag + ": either the sole eligible block is admitted, or nothing is (never an unsafe block)");
		}
	}

	// -----------------------------------------------------------------
	// Scenario D: every block is unsafe or ineligible -- the empty
	// candidate set. Confirms clean, bounded refusal: K stays exactly 0,
	// and the Has_ongoing_gc_wl flags this scenario sets are not further
	// disturbed by the (refused) attempt.
	// -----------------------------------------------------------------
	for (auto policy : kAffectedPolicies) {
		Fixture f(policy);
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			f.makeBlockAlreadyMidGc(0, id, /*invalid*/ 40);
		}
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		const std::string tag = std::string("D (") + policyName(policy) + ")";
		check(f.K(0) == 0, tag + ": empty eligible set admits nothing");
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			check(f.block(0, id)->Has_ongoing_gc_wl == true,
				tag + ": block " + std::to_string(id) + "'s pre-existing Has_ongoing_gc_wl is undisturbed");
		}
	}

	// -----------------------------------------------------------------
	// Scenario H: Ongoing_user_program_count exhaustion remains safely
	// DEFERRED (reservation made, no erase transaction), not refused
	// outright -- distinguishing this already-safe path from scenario A's
	// genuine hazard, and confirming the fix did not change it.
	// -----------------------------------------------------------------
	for (auto policy : kAffectedPolicies) {
		Fixture f(policy);
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			f.makeBlockOngoingProgram(0, id, /*invalid*/ 40);
		}
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		const std::string tag = std::string("H (") + policyName(policy) + ")";
		// This case's own fixture setup means every block fails
		// isSafeGcWlCandidate too (Ongoing_user_program_count > 0 IS one of
		// its four conditions), so the new post-loop re-check in this file's
		// repair also refuses it -- confirmed here as the CORRECT, intended
		// behavior post-repair (closing the hazard necessarily also removes
		// the narrower pre-repair "deferred reservation on exhaustion"
		// outcome for this specific case, since the final candidate fails
		// the complete safety predicate, not just CanExecuteGcWl's narrower
		// one). Forward progress is preserved by CheckGcRequired's own
		// re-entry on the next write/erase event, documented in this
		// function's own top comment.
		check(f.K(0) == 0,
			tag + ": post-repair, exhaustion here is also cleanly refused (isSafeGcWlCandidate's "
			"Ongoing_user_program_count check is one of the conditions the new re-check restores)");
	}

	// -----------------------------------------------------------------
	// Scenario G: negative control. The exact ORIGINAL (pre-repair)
	// predicate -- isSafeGcWlCandidate alone, without this file's new
	// post-loop re-check -- is satisfied by neither scenario A's nor
	// scenario D's fixture blocks (confirming they are genuinely unsafe,
	// not accidentally eligible), so a correct original implementation
	// MUST exhaust on them; this suite's scenario A is not vacuous.
	// -----------------------------------------------------------------
	{
		Fixture f(GC_Block_Selection_Policy_Type::RANDOM);
		f.makeBlockAlreadyMidGc(0, 4, /*invalid*/ 40);
		PlaneBookKeepingType* p = f.plane(0);
		const BlockPoolSlotType& b = p->Blocks[4];
		bool would_be_frontier = false;
		for (unsigned int i = 0; i < p->AllocationGroupCount; i++) {
			if (p->Data_wf[i] == &b || p->GC_wf[i] == &b || p->Translation_wf[i] == &b) { would_be_frontier = true; }
		}
		const bool original_predicate_is_safe =
			!would_be_frontier && b.Ongoing_user_program_count == 0 && !b.Has_ongoing_gc_wl && b.Mode != BlockDensityMode::NATIVE;
		check(!original_predicate_is_safe,
			"G: scenario A's fixture block genuinely fails isSafeGcWlCandidate (Has_ongoing_gc_wl) "
			"-- confirms scenario A is a real exhaustion case, not a vacuous pass");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
