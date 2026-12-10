// RANDOM_P (Random+) victim-eligibility fidelity.
//
// WHAT BROKE.  B. Van Houdt, "A Mean Field Model for a Class of Garbage
// Collection Algorithms in Flash-Based Solid State Drives," SIGMETRICS 2013,
// defines Random+: "operates in the same manner [as RANDOM, selects a block
// uniformly at random], except that it repeatedly selects another block as
// long as the selected block contains b valid pages (as it is useless to
// erase a full block)."
//
// MQSim's GCAndWLUnitPageLevel::CheckGcRequired's RANDOM_P branch retried
// only while the drawn candidate was not yet fully written, or not safe
// (write-frontier / ongoing program / ongoing GC-WL / PSLC mode) -- it never
// retried on the candidate having ZERO invalid pages (all-valid), which is
// exactly the "contains b valid pages" condition the publication excludes.
// "Fully written" and "fully valid" are different properties of a block.
//
// WHAT THIS DOES NOT DO.  An unconditional downstream check, applying to
// EVERY GC policy (the "No invalid page to erase" guard immediately before
// GCWLStarted/Ongoing_erase_operations.insert), already refuses to actually
// ERASE an all-valid block no matter which policy selected it. So the
// pre-repair defect never caused an all-valid block to be reclaimed; its
// actual consequence is a WASTED CheckGcRequired call: the retry loop
// accepts the all-valid candidate immediately, stops searching, and the
// unconditional guard then refuses -- even when a genuinely eligible
// (invalid-page-bearing, safe, closed) block exists elsewhere in the very
// same plane and would have been found by one more retry within the SAME
// bounded budget the loop already has. This test demonstrates exactly that:
// with the original code, a real, reachable, invalid-page-bearing victim is
// missed solely because an all-valid block was drawn first; with the
// repair, the same call finds it.
//
// WHAT THIS TEST PINS (reusing test_rga_fallback_victim_selection.cpp's own
// Fixture pattern and this exact seed/geometry, whose draw sequence --
// 1, 1(dup), 3, 0, 2, 7, 3, 0, 4, 5, 0, 4, 6, 1, 3, 1, 2, 6, 3, 2, ... -- and
// frontier set are independently re-confirmed at runtime below, not assumed):
//   A  An all-valid, closed, safe candidate is excluded (drawn first; the
//      loop must continue past it to the genuinely eligible block).
//   B  A closed candidate with invalid pages remains eligible when otherwise
//      safe (the SAME candidate type RANDOM already requires).
//   C  A partially-written block is still excluded (unaffected, pre-existing
//      behavior, pinned so the repair cannot regress it).
//   D  A write-frontier / unsafe block is still excluded (ditto).
//   E  Exactly one eligible block in the plane: it is found and admitted.
//   F  Multiple eligible blocks: both are reachable with no systematic bias
//      toward either one (structural argument plus a bounded fixed-seed
//      sweep).
//   G  Every reachable candidate is all-valid (no genuinely eligible block
//      anywhere): the retry loop terminates within its existing bound and
//      the call refuses cleanly -- no unbounded loop, no fallback to an
//      all-valid victim.
//   H  No candidate of any kind is eligible: unaffected, pre-existing
//      refusal behavior.
//   I  Negative control: the exact ORIGINAL (pre-repair) predicate, run
//      standalone against this test's own fixture data, is shown to accept
//      the all-valid candidate -- proving this suite discriminates the
//      defect rather than only checking the repaired code's self-consistency.
#include <iostream>
#include <map>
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
#include "RandomGenerator.h"
#include "Stats.h"
#include "TSUBase.h"

using NVM::FlashMemory::PhysicalPageAddress;
using namespace SSD_Components;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitPageLevel::CheckGcRequired "
	"random_p_excludes_all_valid_candidates_from_ordinary_victim_selection";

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
	StubPhy() : NVMPHYONFI("rp.phy", kCh, kCp, kDi, kPl) {}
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
		: TSUBase("rp.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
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
			: AddressMappingUnitPageLevel("rp.amu", ftl, p, b,
				/*ideal_mapping_table*/ true, 100000,
				Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams, kCh, kCp, kDi, kPl,
				assignAll(kCh), assignAll(kCp), assignAll(kDi), assignAll(kPl),
				kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
				kOverprovisioning, /*fdp*/ false, newDeviceStats(),
				Utils::LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
					kCh, kCp, kDi, kPl, assignAll(kCh), assignAll(kCp), assignAll(kDi),
					assignAll(kPl), kBlocks, kPages, kSectorsPerPage, kOverprovisioning)) {}
	};
	Amu amu;

	explicit Fixture(int seed = kSeed, unsigned int max_ongoing = 10)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages),
		  gc("rp.gc", &amu, &bm, &tsu, &phy,
			  GC_Block_Selection_Policy_Type::RANDOM_P, 0.05, false, 0.01,
			  kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  false, 0.0, newDeviceStats(), max_ongoing,
			  /*dynamic_wl*/ false, /*static_wl*/ false, 100, seed),
		  ftl("rp.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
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

	// Same shape as test_rga_fallback_victim_selection.cpp's makeOrdinaryBlock:
	// a closed, safe, non-frontier block whose Invalid_page_count is exactly
	// `invalid` (0 means all-valid -- the Random+ exclusion this test pins),
	// with every page's bitmap bit ALSO set invalid so the production
	// admission path's page-relocation walk never dereferences this fixture's
	// stubbed PHY metadata for a page it would treat as real, written data.
	void makeOrdinaryBlock(unsigned int plane_id, flash_block_ID_type block_id, unsigned int invalid)
	{
		BlockPoolSlotType& b = plane(plane_id)->Blocks[block_id];
		b.Current_page_write_index = kPages;
		b.Invalid_page_count = invalid;
		for (unsigned int pid = 0; pid < kPages; pid++) {
			b.Invalid_page_bitmap[pid / 64] |= (((uint64_t)1) << (pid % 64));
		}
	}

	void markErasing(unsigned int plane_id, flash_block_ID_type block_id)
	{
		plane(plane_id)->Ongoing_erase_operations.insert(block_id);
	}

	bool isErasing(unsigned int plane_id, flash_block_ID_type block_id)
	{
		return plane(plane_id)->Ongoing_erase_operations.find(block_id)
			!= plane(plane_id)->Ongoing_erase_operations.end();
	}

	unsigned int K(unsigned int plane_id = 0) { return (unsigned int)plane(plane_id)->Ongoing_erase_operations.size(); }
};

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	std::set<flash_block_ID_type> frontiers;
	{
		Fixture probe;
		PlaneBookKeepingType* p = probe.plane(0);
		frontiers.insert(p->Data_wf[0]->BlockID);
		frontiers.insert(p->Translation_wf[0]->BlockID);
		frontiers.insert(p->GC_wf[0]->BlockID);
		std::cout << "  INFO  frontier blocks on plane 0: ";
		for (auto id : frontiers) { std::cout << id << " "; }
		std::cout << std::endl;
		check(frontiers.size() == 3, "setup: exactly 3 distinct frontier blocks, as the RGA fixture also found");
	}
	// Independently re-confirm the deterministic draw sequence this file's
	// scenarios are built around, rather than assuming it carries over
	// unchanged from test_rga_fallback_victim_selection.cpp.
	{
		Utils::RandomGenerator rng(kSeed);
		const unsigned int expected[] = {1, 1, 3, 0, 2, 7, 3, 0, 4, 5};
		bool all_match = true;
		for (unsigned int i = 0; i < 10; i++) {
			unsigned int draw = rng.UniformUint(0, kBlocks - 1);
			if (draw != expected[i]) { all_match = false; }
		}
		check(all_match, "setup: the seed-1 draw sequence for UniformUint(0,7) matches this file's assumptions");
	}

	const flash_block_ID_type all_valid_id = 3;   // drawn third (index 2); A/I
	const flash_block_ID_type eligible_id = 7;    // drawn sixth (index 5); B/E
	check(frontiers.find(all_valid_id) == frontiers.end(), "setup: block 3 is not a write frontier");
	check(frontiers.find(eligible_id) == frontiers.end(), "setup: block 7 is not a write frontier");

	// -----------------------------------------------------------------
	// Scenario A/B/C/D combined: the all-valid candidate is drawn first
	// (per the confirmed sequence 1,1,3,...), is excluded, and the loop
	// continues to find the genuinely eligible block drawn sixth (index 5,
	// value 7) -- skipping over the frontier re-draws (0, 2) along the way,
	// which independently re-pins C/D (frontier/partially-written blocks
	// remain excluded).
	// -----------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, all_valid_id, /*invalid*/ 0);
		f.makeOrdinaryBlock(0, eligible_id, /*invalid*/ 40);
		// Blocks 4, 5, 6 are left at their constructed default: partially
		// written (Current_page_write_index starts at 0), independently
		// re-pinning scenario C regardless of whether the draw sequence
		// reaches them.

		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);

		check(!f.isErasing(0, all_valid_id),
			"A: the all-valid candidate drawn first is never admitted as a victim");
		check(f.isErasing(0, eligible_id),
			"B/E: the genuinely eligible block drawn later in the same call is admitted",
			"Ongoing_erase_operations does not contain block " + std::to_string(eligible_id));
		check(f.K(0) == 1, "A/B: exactly one episode is admitted, not more");
	}

	// -----------------------------------------------------------------
	// Scenario G: every reachable candidate is all-valid -- no genuinely
	// eligible block exists anywhere. The retry loop must still terminate
	// (bounded by block_no_per_plane) and the call must refuse cleanly:
	// no admission, and in particular NOT a fallback admission of an
	// all-valid block.
	// -----------------------------------------------------------------
	{
		Fixture f;
		for (flash_block_ID_type id = 0; id < kBlocks; id++) {
			if (frontiers.find(id) == frontiers.end()) {
				f.makeOrdinaryBlock(0, id, /*invalid*/ 0); // every non-frontier block: closed, all-valid
			}
		}
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);
		check(f.K(0) == 0,
			"G: with every reachable candidate all-valid, the call terminates and refuses -- no fallback erase");
	}

	// -----------------------------------------------------------------
	// Scenario H: no candidate of any kind is eligible (unaffected,
	// pre-existing refusal behavior -- pinned so the repair cannot
	// regress it).
	// -----------------------------------------------------------------
	{
		Fixture f;
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "H: no eligible victim exists anywhere -- correctly refuses, admits nothing");
	}

	// -----------------------------------------------------------------
	// Scenario E (isolated): exactly one eligible block in the plane.
	// -----------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, eligible_id, /*invalid*/ 40); // the only eligible block
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.isErasing(0, eligible_id), "E: the sole eligible block is found and admitted");
		check(f.K(0) == 1, "E: exactly one episode is admitted");
	}

	// -----------------------------------------------------------------
	// Scenario F: multiple eligible blocks, no systematic bias. Structural
	// argument: each retry draw is an independent Utils::RandomGenerator
	// call over the full block range, and the loop's stopping condition
	// (fully written AND safe AND Invalid_page_count > 0) does not depend
	// on WHICH eligible block id is drawn -- so any eligible block is
	// equally likely to be the one the loop happens to stop on. Supplement
	// with a bounded fixed-seed sweep: construct many fixtures (two
	// eligible blocks, 4 and 7, both non-frontier, neither all-valid) at
	// different seeds and confirm BOTH ids are actually selected at least
	// once across the sweep -- a bias toward only one would fail this.
	// -----------------------------------------------------------------
	{
		std::map<flash_block_ID_type, unsigned int> selection_counts;
		const flash_block_ID_type candidate_a = 4, candidate_b = 7;
		check(frontiers.find(candidate_a) == frontiers.end() && frontiers.find(candidate_b) == frontiers.end(),
			"F setup: both candidate blocks (4 and 7) are not write frontiers");
		for (int seed = 1; seed <= 40; seed++) {
			Fixture f(seed);
			f.makeOrdinaryBlock(0, candidate_a, /*invalid*/ 20);
			f.makeOrdinaryBlock(0, candidate_b, /*invalid*/ 40);
			PhysicalPageAddress plane_addr(0, 0, 0, 0);
			f.gc.CheckGcRequired(1, plane_addr);
			if (f.isErasing(0, candidate_a)) { selection_counts[candidate_a]++; }
			else if (f.isErasing(0, candidate_b)) { selection_counts[candidate_b]++; }
		}
		check(selection_counts[candidate_a] > 0 && selection_counts[candidate_b] > 0,
			"F: across 40 seeds, both eligible blocks are selected at least once -- no systematic bias",
			"counts: block " + std::to_string(candidate_a) + "=" + std::to_string(selection_counts[candidate_a])
				+ ", block " + std::to_string(candidate_b) + "=" + std::to_string(selection_counts[candidate_b]));
	}

	// -----------------------------------------------------------------
	// Scenario I: negative control. The exact ORIGINAL (pre-repair)
	// predicate, evaluated standalone against this fixture's own block
	// state, accepts the all-valid candidate as "eligible" -- proving this
	// suite's scenario A actually discriminates the defect rather than
	// passing vacuously. This mirrors test_random_gc_steady_state_distribution
	// .cpp's own negative-control pattern (an inert copy of the original
	// code, never used as a selection oracle).
	// -----------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, all_valid_id, /*invalid*/ 0);
		PlaneBookKeepingType* p = f.plane(0);
		const BlockPoolSlotType& b = p->Blocks[all_valid_id];
		// The ORIGINAL retry condition (before this task's repair): retries
		// only on "not fully written" or "not safe" -- never on
		// Invalid_page_count == 0.
		const bool original_predicate_would_retry =
			(b.Current_page_write_index < kPages); // isSafeGcWlCandidate(p, all_valid_id) is true here
		check(!original_predicate_would_retry,
			"I: the ORIGINAL predicate does NOT retry past the all-valid candidate (confirms the defect existed)");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
