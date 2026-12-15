// RGA victim selection is bounded by the population it samples (the "RGA hang").
//
// WHAT BROKE.  GCAndWLUnitPageLevel::CheckGcRequired's RGA branch drew blocks
// uniformly, with replacement, until its sample held rga_set_size =
// log2(block_no_per_plane) DISTINCT blocks that are not being erased and pass
// isSafeGcWlCandidate.  When a plane has fewer such blocks than that -- a small,
// nearly full plane whose write frontiers, in-flight programs and ongoing GC/WL
// leave less than log2(blocks) candidates -- the loop can never finish: nothing
// it waits on changes while it spins, and the simulation hangs at 100% CPU
// inside a single event.
//
// THE FIX.  The population is counted first (stopping at rga_set_size).  With
// at least rga_set_size candidates the original loop runs unchanged -- same
// draws, same victim.  With fewer, the whole population is the sample, taken
// without a draw.  With none, GC is deferred (return), as the other policies
// already defer.
//
// WHAT THIS FILE PINS (8 blocks per plane, so rga_set_size = 3):
//   A  no candidate at all: returns, admits nothing, no hang.
//   B  one candidate (< rga_set_size) with invalid pages: it is admitted.
//   C  two candidates: the one with more invalid pages is admitted.
//   D  candidates exist but none has an invalid page: nothing is admitted.
//   E  enough candidates: the victim is exactly the one the ORIGINAL loop picks
//      with the same seed, i.e. ordinary runs are unchanged.
// Every call runs under alarm(10): a hang is a test failure, not a stuck suite.
#include <csignal>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <unistd.h>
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
	"rga_sample_is_bounded_by_its_population";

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


bool isFrontier(Fixture& f, flash_block_ID_type id)
{
	PlaneBookKeepingType* p = f.plane(0);
	for (unsigned int i = 0; i < p->AllocationGroupCount; i++) {
		if (p->Data_wf[i] == &p->Blocks[id] || p->GC_wf[i] == &p->Blocks[id]
			|| p->Translation_wf[i] == &p->Blocks[id]) {
			return true;
		}
	}
	return false;
}

std::vector<flash_block_ID_type> nonFrontier(Fixture& f)
{
	std::vector<flash_block_ID_type> out;
	for (flash_block_ID_type id = 0; id < kBlocks; id++) {
		if (!isFrontier(f, id)) { out.push_back(id); }
	}
	return out;
}

void onAlarm(int)
{
	const char msg[] = "  FAIL  CheckGcRequired(RGA) did not return within 10 s: the victim "
		"sample is unbounded (RGA hang)\nRESULT: FAIL\n";
	ssize_t ignored = write(1, msg, sizeof(msg) - 1);
	(void)ignored;
	_exit(1);
}

void runGc(Fixture& f)
{
	alarm(10);
	f.gc.CheckGcRequired(/*free_block_pool_size*/ 1, PhysicalPageAddress(0, 0, 0, 0));
	alarm(0);
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::signal(SIGALRM, onAlarm);
	const GC_Block_Selection_Policy_Type RGA = GC_Block_Selection_Policy_Type::RGA;

	{
		Fixture f(RGA);
		const std::vector<flash_block_ID_type> ids = nonFrontier(f);
		check(ids.size() >= 3, "setup: at least rga_set_size (3) non-frontier blocks exist",
			std::to_string(ids.size()));
	}

	// A: no candidate at all.
	{
		Fixture f(RGA);
		for (flash_block_ID_type id : nonFrontier(f)) { f.makeBlockAlreadyMidGc(0, id, 40); }
		runGc(f);
		check(f.K(0) == 0, "A: with no samplable block RGA returns and admits nothing",
			"K=" + std::to_string(f.K(0)));
	}

	// B: one candidate, fewer than rga_set_size.
	{
		Fixture f(RGA);
		const std::vector<flash_block_ID_type> ids = nonFrontier(f);
		for (flash_block_ID_type id : ids) { f.makeBlockAlreadyMidGc(0, id, 40); }
		const flash_block_ID_type only = ids.back();
		f.makeOrdinaryBlock(0, only, 40);
		f.block(0, only)->Has_ongoing_gc_wl = false;
		runGc(f);
		check(f.K(0) == 1 && f.isErasing(0, only),
			"B: the sole samplable block, holding invalid pages, is admitted",
			"K=" + std::to_string(f.K(0)));
	}

	// C: two candidates; the more-invalid one wins.
	{
		Fixture f(RGA);
		const std::vector<flash_block_ID_type> ids = nonFrontier(f);
		for (flash_block_ID_type id : ids) { f.makeBlockAlreadyMidGc(0, id, 40); }
		const flash_block_ID_type low = ids[0], high = ids[1];
		f.makeOrdinaryBlock(0, low, 10);
		f.block(0, low)->Has_ongoing_gc_wl = false;
		f.makeOrdinaryBlock(0, high, 50);
		f.block(0, high)->Has_ongoing_gc_wl = false;
		runGc(f);
		check(f.K(0) == 1 && f.isErasing(0, high) && !f.isErasing(0, low),
			"C: of two samplable blocks the one with more invalid pages is admitted",
			"K=" + std::to_string(f.K(0)));
	}

	// D: candidates exist, but none has anything to reclaim.
	{
		Fixture f(RGA);
		const std::vector<flash_block_ID_type> ids = nonFrontier(f);
		for (flash_block_ID_type id : ids) { f.makeBlockAlreadyMidGc(0, id, 40); }
		for (size_t i = 0; i < 2; i++) {
			f.makeOrdinaryBlock(0, ids[i], 0);
			f.block(0, ids[i])->Invalid_page_count = 0;
			f.block(0, ids[i])->Has_ongoing_gc_wl = false;
		}
		runGc(f);
		check(f.K(0) == 0, "D: samplable blocks with no invalid page are not admitted",
			"K=" + std::to_string(f.K(0)));
	}

	// E: an ordinary plane. The victim must be the one the ORIGINAL loop picks
	// from the same seed, so runs that always found victims are unchanged.
	for (int seed = 1; seed <= 20; seed++) {
		Fixture f(RGA, seed);
		const std::vector<flash_block_ID_type> ids = nonFrontier(f);
		std::set<flash_block_ID_type> samplable(ids.begin(), ids.end());
		for (flash_block_ID_type id : ids) { f.makeOrdinaryBlock(0, id, 5 + 7 * (unsigned int)id); }
		// The original algorithm, replayed on an identically seeded generator.
		Utils::RandomGenerator rng(seed);
		std::set<flash_block_ID_type> sample;
		while (sample.size() < 3) {
			const flash_block_ID_type b = rng.UniformUint(0, kBlocks - 1);
			if (samplable.count(b)) { sample.insert(b); }
		}
		flash_block_ID_type expected = *sample.begin();
		for (flash_block_ID_type b : sample) {
			if (f.block(0, b)->Invalid_page_count > f.block(0, expected)->Invalid_page_count) { expected = b; }
		}
		runGc(f);
		check(f.K(0) == 1 && f.isErasing(0, expected),
			"E (seed " + std::to_string(seed) + "): with enough candidates the victim is the "
			"original loop's own pick", "expected block " + std::to_string(expected));
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
