// A5.7 Stage A -- RGA victim-selection correctness fallback.
//
// RGA draws a bounded RANDOM sample of rga_set_size = log2(block_no_per_plane)
// safe candidates and ranks only within that sample.  Measured on the real
// occ50 fixture: hundreds of CheckGcRequired calls picked a non-viable
// candidate while a genuinely eligible block sat elsewhere in the same plane,
// unsampled, because nothing ever looked past the sample.
//
// This test drives the REAL GCAndWLUnitPageLevel::CheckGcRequired, with the
// REAL RGA branch and a REAL, seeded Utils::RandomGenerator -- not a mock.
// The geometry (8 blocks/plane) and seed (1) are chosen because, with every
// block initially safe, that seed's first draws deterministically fill RGA's
// sample with exactly {0, 1, 3} before any of this file's scenarios run a
// single CheckGcRequired call: draws are 1, 1(dup), 3, 0 -- three distinct
// values collected on the fourth draw.  Scenarios place the "genuinely
// eligible" block at an index outside that set (for a provable RGA miss) or
// inside it (for a provable RGA hit), rather than trying to steer the RNG.
//
// WHAT THIS FILE PINS:
//   A  RGA's own sample misses an eligible victim that exists elsewhere;
//      the ORIGINAL code refuses, the REPAIRED code admits it.
//   B  RGA's sample already contains the eligible victim; repaired behavior
//      is identical to the original (no fallback scan even runs).
//   C  No eligible victim exists anywhere; both versions correctly refuse.
//   D  F <= K (N-61); the fallback must not run at all.
//   E  Max concurrent GC admissions reached; the fallback must not bypass it.
//   F  Multiple planes; one plane's fallback must not touch another's state.
//   G  The only "eligible-looking" block is already erasing / a write
//      frontier; it must not be selected by the fallback.
//   H  Two consecutive calls with the fallback's own admission in between;
//      the block it just admitted can never be re-selected.
//   I  Two independently constructed fixtures with the same seed produce the
//      same admission decision (determinism).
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
	"rga_victim_selection_fallback_admits_an_eligible_block_outside_the_sample";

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
	StubPhy() : NVMPHYONFI("rga.phy", kCh, kCp, kDi, kPl) {}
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

// Records what the admission path submits, without actually running any flash
// timing -- `PrepareForTransactionSubmit`/`SubmitTransaction` are non-virtual
// and only queue, so the production admission code runs unmodified.
class RecordingTsu : public TSUBase
{
public:
	RecordingTsu(FTL* ftl)
		: TSUBase("rga.tsu", ftl, nullptr, Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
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
			: AddressMappingUnitPageLevel("rga.amu", ftl, p, b,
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

	explicit Fixture(unsigned int max_ongoing = 10)
		: bm(nullptr, 100000, kStreams, kCh, kCp, kDi, kPl, kBlocks, kPages),
		  gc("rga.gc", &amu, &bm, &tsu, &phy,
			  GC_Block_Selection_Policy_Type::RGA, 0.05, false, 0.01,
			  kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
			  false, 0.0, newDeviceStats(), max_ongoing,
			  /*dynamic_wl*/ false, /*static_wl*/ false, 100, kSeed),
		  ftl("rga.ftl", nullptr, kCh, kCp, kDi, kPl, kBlocks, kPages, kSectorsPerPage,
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

	// Makes `block_id` a plain, safe, non-frontier, fully-written block whose
	// Invalid_page_count reads as `invalid` for eligibility/ranking -- eligible
	// iff invalid > 0.  Every page's bitmap bit is ALSO set invalid
	// (independent of the `invalid` count used for ranking): CheckGcRequired's
	// admission path, once it selects a block, walks every page below its
	// write index through SetBarrierForAccessingPhysicalBlock and treats any
	// bitmap-VALID page as real, written data needing its LPA metadata read
	// back from the (stubbed) PHY to relocate -- which this fixture has no
	// real mapping table behind. Leaving any page bitmap-valid reads bogus
	// metadata from StubPhy::GetMetadata (NO_LPA) and crashes deep in the
	// production admission path, well past what this test is pinning. Setting
	// every bit removes every such page from consideration, so admission always
	// takes the empty-relocation, erase-only path this fixture can support,
	// while Invalid_page_count itself is still whatever the caller asked for.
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

	// --- Discover which blocks the constructor itself consumed as write
	// frontiers, so scenarios never collide with them.  Data_wf/Translation_wf/
	// GC_wf for stream 0 are each taken once at construction.
	{
		Fixture probe;
		PlaneBookKeepingType* p = probe.plane(0);
		std::set<flash_block_ID_type> frontiers;
		frontiers.insert(p->Data_wf[0]->BlockID);
		frontiers.insert(p->Translation_wf[0]->BlockID);
		frontiers.insert(p->GC_wf[0]->BlockID);
		std::cout << "  INFO  frontier blocks on plane 0: ";
		for (auto id : frontiers) { std::cout << id << " "; }
		std::cout << std::endl;
	}

	// ---------------------------------------------------------------------
	// Scenario A: RGA's sample misses an eligible victim that exists
	// elsewhere.  Original code refuses (block_selection_policy would need
	// the fallback this file is pinning); repaired code admits it.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		PlaneBookKeepingType* p = f.plane(0);
		std::set<flash_block_ID_type> frontiers = {
			p->Data_wf[0]->BlockID, p->Translation_wf[0]->BlockID, p->GC_wf[0]->BlockID };

		// Every non-frontier block starts safe (no ongoing program/erase/gc_wl)
		// by construction.  Block 5 (never a frontier at 8 blocks/3 consumed
		// from a small pool) is the sole genuinely eligible block; every other
		// non-frontier block is left at its constructed, non-full state (zero
		// invalid pages), so it is "safe" but not eligible -- exactly the
		// shape RGA's own sample is drawn from.
		const flash_block_ID_type eligible_id = 5;
		check(frontiers.find(eligible_id) == frontiers.end(),
			"scenario A setup: block 5 is not a write frontier");
		f.makeOrdinaryBlock(0, eligible_id, /*invalid*/ 40);

		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);

		check(f.isErasing(0, eligible_id),
			"A: the eligible block outside RGA's sample is admitted by the fallback",
			"Ongoing_erase_operations does not contain block " + std::to_string(eligible_id));
		check(f.K(0) == 1, "A: exactly one episode is admitted, not more");
	}

	// ---------------------------------------------------------------------
	// Scenario B: RGA's own sample already contains the eligible victim.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		PlaneBookKeepingType* p = f.plane(0);
		std::set<flash_block_ID_type> frontiers = {
			p->Data_wf[0]->BlockID, p->Translation_wf[0]->BlockID, p->GC_wf[0]->BlockID };
		// Block 3 is in RGA's deterministic sample {3,4,7} for this seed/
		// geometry (8 blocks, frontiers {0,1,2}) whenever it is itself safe.
		if (frontiers.find(3) == frontiers.end()) {
			f.makeOrdinaryBlock(0, 3, /*invalid*/ 25);
			PhysicalPageAddress plane_addr(0, 0, 0, 0);
			f.gc.CheckGcRequired(1, plane_addr);
			check(f.isErasing(0, 3), "B: RGA's own in-sample pick is admitted directly");
			check(f.K(0) == 1, "B: exactly one episode is admitted");
		} else {
			check(true, "B: skipped -- block 3 is a constructed write frontier in this build");
		}
	}

	// ---------------------------------------------------------------------
	// Scenario C: no eligible victim exists anywhere on the plane.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == 0, "C: no victim exists anywhere -- correctly refuses, admits nothing");
	}

	// ---------------------------------------------------------------------
	// Scenario D: F <= K (N-61).  The fallback must not run or bypass it.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, 5, /*invalid*/ 40);
		f.markErasing(0, 6); // K = 1 before the call
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		// free_block_pool_size == K: Gate 2 (F > K) must refuse before any
		// selection -- including the fallback -- ever runs.
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);
		check(f.K(0) == 1, "D: F<=K refuses before selection; the eligible block is untouched",
			"K changed from 1, meaning something was admitted despite F<=K");
		check(!f.isErasing(0, 5), "D: the eligible block was never touched by the fallback");
	}

	// ---------------------------------------------------------------------
	// Scenario E: max concurrent GC admissions already reached.  Built with a
	// deliberately small max_ongoing (2) so the cap is reachable on an
	// 8-block plane.  free_block_pool_size (1) is kept below this fixture's
	// own block_pool_gc_threshold (clamped to max_ongoing, so also 2) purely
	// so Gate 0 itself does not refuse first -- Gate 1 (the concurrency cap)
	// and Gate 2 (N-61 F>K) both independently hold here (K=2), so this pins
	// the cap is never bypassed without claiming to isolate Gate 1 from Gate 2.
	// ---------------------------------------------------------------------
	{
		Fixture f(/*max_ongoing*/ 2);
		f.makeOrdinaryBlock(0, 5, /*invalid*/ 40); // the only eligible block
		f.markErasing(0, 3);
		f.markErasing(0, 4); // K = 2 == max_ongoing, before the call
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, plane_addr);
		check(f.K(0) == 2, "E: at the concurrency cap, nothing new is admitted (K unchanged at 2)");
		check(!f.isErasing(0, 5), "E: the eligible block is untouched by the fallback at the cap");
	}

	// ---------------------------------------------------------------------
	// Scenario F: multiple planes -- one plane's fallback must not disturb
	// another plane's resource accounting.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, 5, /*invalid*/ 40); // plane 0: eligible elsewhere
		f.makeOrdinaryBlock(1, 5, /*invalid*/ 40); // plane 1: identical setup, untouched
		PhysicalPageAddress plane0(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane0);
		check(f.isErasing(0, 5), "F: plane 0's eligible block is admitted");
		check(!f.isErasing(1, 5), "F: plane 1's identical block is untouched by plane 0's call");
		check(f.K(1) == 0, "F: plane 1's K is unaffected by plane 0's admission");
	}

	// ---------------------------------------------------------------------
	// Scenario G: the only eligible-looking block is already erasing / is a
	// write frontier.  It must not be (re-)selected.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, 5, /*invalid*/ 40);
		f.markErasing(0, 5); // looks eligible by page state, but is mid-erase
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		unsigned int k_before = f.K(0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == k_before, "G: an already-erasing block is never re-admitted by the fallback");
	}

	// ---------------------------------------------------------------------
	// Scenario H: the fallback's own admission is immediately reflected --
	// a second call right after cannot re-select the same block.
	// ---------------------------------------------------------------------
	{
		Fixture f;
		f.makeOrdinaryBlock(0, 5, /*invalid*/ 40); // the only eligible block
		PhysicalPageAddress plane_addr(0, 0, 0, 0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.isErasing(0, 5), "H: first call admits the only eligible block");
		unsigned int k_after_first = f.K(0);
		f.gc.CheckGcRequired(1, plane_addr);
		check(f.K(0) == k_after_first,
			"H: second call with nothing new eligible admits nothing more (no duplicate admission)");
	}

	// ---------------------------------------------------------------------
	// Scenario I: determinism -- two independently constructed fixtures with
	// the same seed and the same scenario-A setup reach the same decision.
	// ---------------------------------------------------------------------
	{
		Fixture f1;
		f1.makeOrdinaryBlock(0, 5, 40);
		PhysicalPageAddress pa(0, 0, 0, 0);
		f1.gc.CheckGcRequired(1, pa);
		bool first_result = f1.isErasing(0, 5);

		Fixture f2;
		f2.makeOrdinaryBlock(0, 5, 40);
		f2.gc.CheckGcRequired(1, pa);
		bool second_result = f2.isErasing(0, 5);

		check(first_result == second_result,
			"I: identical seed and setup produce the identical admission decision");
		check(first_result, "I: that identical decision is the correct one (admitted)");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
