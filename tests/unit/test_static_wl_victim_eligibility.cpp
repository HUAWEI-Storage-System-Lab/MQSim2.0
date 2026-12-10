// Static wear levelling must choose the coldest block it can actually migrate.
//
// THE DEFECT.  `runStaticWearleveling` asked
// `FlashBlockManagerBase::GetColdestBlockId` for a victim and then tested the
// answer with `isSafeGcWlCandidate`.  That selector minimises Erase_count over
// EVERY block of the plane -- the free pool and the three write-frontier sets
// included.  While any block of the plane has never been erased, that block is
// the global minimum; it is also, necessarily, a block holding nothing to move.
// The test rejected it and the function returned, so the eligible blocks behind
// it were never considered at all.
//
// Measured on the shipped tests/storage/fixtures/gc_pressure fixture with the
// threshold lowered to 1, which is the only setting its true erase spread ever
// reaches:
//
//     erase completions 152   trigger fired 152   runStaticWearleveling 152
//     candidate rejected 152  of which write frontier 152
//     candidates never erased 152   candidates never written 152
//     static wear-levelling executions 0
//
// Every selection was the same kind of block: an unwritten write frontier.  The
// feature could not do any work in that state, and lowering the threshold made
// it fail 152 times instead of 0.
//
// THE CONTRACT THIS PINS.  A candidate must hold no free page (A), must not be a
// write frontier of any allocation group (B), and must be quiescent -- no erase
// in flight, no GC/WL episode, no outstanding user program (C).  The victim is
// the minimum-erase block AMONG THOSE, chosen by excluding the ineligible before
// taking the minimum rather than by taking the minimum and then rejecting it.
//
// WHAT IS DELIBERATELY NOT COVERED.  `runStaticWearleveling` continues into
// SetBarrierForAccessingPhysicalBlock and the transaction path, which need a
// mapping unit, a TSU and a running engine.  As in test_static_wl_erase_spread,
// this file drives it as far as the bookkeeping and stops there by leaving an
// ongoing user read on the chosen block so `CanExecuteGcWl` returns false -- the
// production deferral, not a test hook.  The threshold policy and the erase-spread
// metric are test_static_wl_erase_spread's subject and are untouched here; the
// movement accounting inside the loop (corrected separately) is past
// where this file stops driving the function and is not exercised here.
#include <iostream>
#include <string>
#include <vector>

#include "FlashBlockManagerMultiStream.h"
#include "GCAndWLUnitBase.h"
#include "Stats.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::GC_Block_Selection_Policy_Type;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER GCAndWLUnitBase::runStaticWearleveling "
	"victim_is_the_coldest_eligible_block";

const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 16, kPages = 16, kThreshold = 2;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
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
	return condition;
}

class PlaneProbe : public SSD_Components::FlashBlockManagerMultiStream
{
public:
	using FlashBlockManagerMultiStream::FlashBlockManagerMultiStream;

	SSD_Components::PlaneBookKeepingType& plane() { return plane_manager[0][0][0][0]; }
	SSD_Components::BlockPoolSlotType& block(unsigned int b) { return plane().Blocks[b]; }

	// Fully written: every page programmed, none of them free.  `fill` uses the
	// manager's own pagesPerBlock, which is what IsBlockFullyWritten asks about.
	void MakeFullyWritten(unsigned int b) { block(b).Current_page_write_index = (flash_page_ID_type)pagesPerBlock; }
	void MakePartlyWritten(unsigned int b, unsigned int pages) { block(b).Current_page_write_index = (flash_page_ID_type)pages; }
	void MakeUnwritten(unsigned int b) { block(b).Current_page_write_index = 0; }

	// An invalidated page inside a fully written block, booked in both places the
	// production bookkeeping keeps it.
	void InvalidatePage(unsigned int b, unsigned int page)
	{
		block(b).Invalid_page_bitmap[page / 64] |= ((uint64_t)1 << (page % 64));
		block(b).Invalid_page_count++;
		plane().Invalid_pages_count++;
		plane().Invalid_pages_count_in_blocks++;
	}

	void SetEraseCount(unsigned int b, unsigned int n) { block(b).Erase_count = n; }
	void SetOngoingUserRead(unsigned int b, int n) { block(b).Ongoing_user_read_count = n; }
	void SetOngoingUserProgram(unsigned int b, int n) { block(b).Ongoing_user_program_count = n; }
	void SetHasOngoingGcWl(unsigned int b, bool v) { block(b).Has_ongoing_gc_wl = v; }
	void InsertOngoingErase(unsigned int b) { plane().Ongoing_erase_operations.insert((flash_block_ID_type)b); }

	bool IsFrontier(unsigned int b) const
	{
		const SSD_Components::PlaneBookKeepingType& p = plane_manager[0][0][0][0];
		for (unsigned int i = 0; i < p.AllocationGroupCount; i++) {
			if (p.Data_wf[i] == &p.Blocks[b] || p.GC_wf[i] == &p.Blocks[b] || p.Translation_wf[i] == &p.Blocks[b]) {
				return true;
			}
		}
		return false;
	}
	unsigned int DataFrontier() const { return plane_manager[0][0][0][0].Data_wf[0]->BlockID; }
	unsigned int GcFrontier() const { return plane_manager[0][0][0][0].GC_wf[0]->BlockID; }
	unsigned int TranslationFrontier() const { return plane_manager[0][0][0][0].Translation_wf[0]->BlockID; }

	bool HasOngoingErase(unsigned int b) const
	{
		const auto& s = plane_manager[0][0][0][0].Ongoing_erase_operations;
		return s.find((flash_block_ID_type)b) != s.end();
	}
	std::size_t OngoingEraseCount() const { return plane_manager[0][0][0][0].Ongoing_erase_operations.size(); }
	bool MarkedGcWl(unsigned int b) const { return plane_manager[0][0][0][0].Blocks[b].Has_ongoing_gc_wl; }
};

class WlProbe : public GCAndWLUnitBase
{
public:
	WlProbe(SSD_Components::FlashBlockManagerBase* fbm, SSD_Components::DeviceStats& stats)
		: GCAndWLUnitBase("wl.victim.eligibility", nullptr, fbm, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  /*gc_threshold*/ 0.05, /*preemptible_gc_enabled*/ false,
		                  /*gc_hard_threshold*/ 0.005,
		                  kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		                  /*sector_no_per_page*/ 8, /*use_copyback*/ false,
		                  /*rho*/ 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  /*dynamic_wearleveling_enabled*/ false,
		                  /*static_wearleveling_enabled*/ true,
		                  kThreshold, /*seed*/ 1, stats) {}

	// Only the production entry point.  Eligibility is asserted through the block
	// this chooses, never by calling the predicate -- so this file compiles against
	// the pre-repair tree and fails there, which a current-only test could not do.
	void RunStaticWl(const PhysicalPageAddress& a) { runStaticWearleveling(a); }

	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

// A plane in which every block is worn to `baseline` erases and fully written,
// except the frontiers, which the manager has just taken and which are therefore
// unwritten and never erased -- the state the defect was measured in.
struct Fixture
{
	SSD_Components::DeviceStats stats;
	PlaneProbe bm;
	WlProbe wl;
	PhysicalPageAddress plane;

	explicit Fixture(unsigned int baseline = 10)
		: bm(nullptr, 100000, /*streams*/ 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages),
		  wl(&bm, stats), plane(0, 0, 0, 0, 0, 0)
	{
		for (unsigned int b = 0; b < kBlocks; b++) {
			if (bm.IsFrontier(b)) {
				continue;
			}
			bm.SetEraseCount(b, baseline);
			bm.MakeFullyWritten(b);
		}
	}
	// Stop the production path at CanExecuteGcWl, as the sibling test does, so the
	// bookkeeping is observable without a mapping unit or a TSU.
	void pinWithOngoingRead(unsigned int b) { bm.SetOngoingUserRead(b, 1); }
};

unsigned int firstNonFrontier(PlaneProbe& bm, unsigned int from = 0)
{
	for (unsigned int b = from; b < kBlocks; b++) {
		if (!bm.IsFrontier(b)) return b;
	}
	return kBlocks;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  The regression.  A colder ineligible block must not hide the
	//          eligible ones behind it. -------------------------------------
	{
		Fixture f;
		const unsigned int cold = firstNonFrontier(f.bm);
		f.bm.SetEraseCount(cold, 5);          // coldest ELIGIBLE block
		f.pinWithOngoingRead(cold);

		// The unfiltered selector still names an unwritten frontier at erase 0 --
		// that is its contract and GC depends on it.
		const flash_block_ID_type global = f.bm.GetColdestBlockId(f.plane);
		check(f.bm.IsFrontier(global),
			"A: the unfiltered selector still names a write frontier, as the defect found it",
			"named block " + std::to_string(global));
		check(f.bm.block(global).Erase_count == 0 && f.bm.block(global).Current_page_write_index == 0,
			"A: and that block is never erased and never written -- it has nothing to migrate");

		f.wl.RunStaticWl(f.plane);

		check(f.bm.HasOngoingErase(cold),
			"A: static wear levelling nevertheless started on the coldest ELIGIBLE block",
			"expected block " + std::to_string(cold) + ", ongoing erases " + std::to_string(f.bm.OngoingEraseCount()));
		check(!f.bm.HasOngoingErase(global),
			"A: and not on the ineligible global minimum");
		check(f.bm.OngoingEraseCount() == 1,
			"A: exactly one block was taken",
			"count " + std::to_string(f.bm.OngoingEraseCount()));
	}

	// ---- B.  Condition A -- a block with free pages is not a victim. -------
	{
		Fixture f;
		const unsigned int unwritten = firstNonFrontier(f.bm);
		const unsigned int partial = firstNonFrontier(f.bm, unwritten + 1);
		const unsigned int full = firstNonFrontier(f.bm, partial + 1);

		f.bm.SetEraseCount(unwritten, 1); f.bm.MakeUnwritten(unwritten);
		f.bm.SetEraseCount(partial, 2);   f.bm.MakePartlyWritten(partial, kPages / 2);
		f.bm.SetEraseCount(full, 3);      // already fully written by the fixture
		f.pinWithOngoingRead(full);

		f.wl.RunStaticWl(f.plane);
		check(!f.bm.HasOngoingErase(unwritten),
			"B: an unwritten block is not taken, however cold");
		check(!f.bm.HasOngoingErase(partial),
			"B: a partially written block is not taken -- a non-zero write index is not 'full'");
		check(f.bm.HasOngoingErase(full) && f.bm.OngoingEraseCount() == 1,
			"B: the victim is the fully written block at erase 3, passed to by both colder ones",
			"expected " + std::to_string(full) + ", ongoing erases " + std::to_string(f.bm.OngoingEraseCount()));
	}

	// ---- C.  Condition A -- invalid pages do not disqualify a full block. --
	{
		Fixture f;
		const unsigned int victim = firstNonFrontier(f.bm);
		f.bm.SetEraseCount(victim, 4);
		for (unsigned int p = 0; p < kPages / 2; p++) {
			f.bm.InvalidatePage(victim, p);
		}
		f.pinWithOngoingRead(victim);

		check(f.bm.block(victim).Invalid_page_count == kPages / 2,
			"C: the block carries invalidated pages");
		f.wl.RunStaticWl(f.plane);
		check(f.bm.HasOngoingErase(victim),
			"C: a fully written block with invalid pages is still taken -- 'no FREE page' is the test, not 'all valid'",
			"expected " + std::to_string(victim) + ", ongoing erases " + std::to_string(f.bm.OngoingEraseCount()));
	}

	// ---- D.  Condition B -- every write frontier is excluded. --------------
	{
		Fixture f;
		// Pose each frontier as the coldest, fully written block in the plane.  Only
		// the frontier role may keep it out.
		const unsigned int fronts[3] = { f.bm.DataFrontier(), f.bm.GcFrontier(), f.bm.TranslationFrontier() };
		const char* names[3] = { "the data write frontier", "the GC write frontier", "the translation write frontier" };
		for (unsigned int i = 0; i < 3; i++) {
			f.bm.SetEraseCount(fronts[i], 0);
			f.bm.MakeFullyWritten(fronts[i]);
		}
		const unsigned int eligible = firstNonFrontier(f.bm);
		f.bm.SetEraseCount(eligible, 7);
		f.pinWithOngoingRead(eligible);
		f.wl.RunStaticWl(f.plane);
		for (unsigned int i = 0; i < 3; i++) {
			check(!f.bm.HasOngoingErase(fronts[i]),
				std::string("D: ") + names[i] + " is excluded even when it is full and the coldest block in the plane",
				"block " + std::to_string(fronts[i]) + " was taken");
		}
		check(f.bm.HasOngoingErase(eligible) && f.bm.OngoingEraseCount() == 1,
			"D: and the scan passes over all three to reach the real candidate at erase 7",
			"expected " + std::to_string(eligible) + ", ongoing erases " + std::to_string(f.bm.OngoingEraseCount()));
	}

	// ---- E.  Condition C -- the block must be quiescent. -------------------
	{
		Fixture f;
		const unsigned int erasing = firstNonFrontier(f.bm);
		const unsigned int gcwl = firstNonFrontier(f.bm, erasing + 1);
		const unsigned int programming = firstNonFrontier(f.bm, gcwl + 1);
		const unsigned int clean = firstNonFrontier(f.bm, programming + 1);

		f.bm.SetEraseCount(erasing, 0);     f.bm.InsertOngoingErase(erasing);
		f.bm.SetEraseCount(gcwl, 1);        f.bm.SetHasOngoingGcWl(gcwl, true);
		f.bm.SetEraseCount(programming, 2); f.bm.SetOngoingUserProgram(programming, 1);
		f.bm.SetEraseCount(clean, 8);
		f.pinWithOngoingRead(clean);

		f.wl.RunStaticWl(f.plane);
		check(!f.bm.MarkedGcWl(erasing),
			"E: a block with an erase already in flight is not taken");
		check(!f.bm.HasOngoingErase(gcwl),
			"E: a block with a GC/WL episode already running is not taken");
		check(!f.bm.HasOngoingErase(programming),
			"E: a block with an outstanding user program is not taken");
		check(f.bm.HasOngoingErase(clean),
			"E: and the quiescent block at erase 8 is taken instead of any of the three colder ones");
		check(f.bm.OngoingEraseCount() == 2,
			"E: the pre-existing ongoing erase is left exactly as it was -- one was posed, one was added",
			"count " + std::to_string(f.bm.OngoingEraseCount()));
	}

	// ---- F.  Minimum among the eligible, with the existing tie-break. ------
	{
		Fixture f;
		const unsigned int a = firstNonFrontier(f.bm);
		const unsigned int b = firstNonFrontier(f.bm, a + 1);
		const unsigned int c = firstNonFrontier(f.bm, b + 1);
		f.bm.SetEraseCount(a, 6);
		f.bm.SetEraseCount(b, 6);   // tie with a, at a higher index
		f.bm.SetEraseCount(c, 9);
		f.pinWithOngoingRead(a);

		f.wl.RunStaticWl(f.plane);
		check(f.bm.HasOngoingErase(a),
			"F: a tie on erase count goes to the lower block index, as the unfiltered selector has always done",
			"expected " + std::to_string(a) + ", ongoing " + std::to_string(f.bm.OngoingEraseCount()));
		check(!f.bm.HasOngoingErase(b) && !f.bm.HasOngoingErase(c),
			"F: and no other block was taken");
	}

	// ---- G.  No eligible block -- the existing no-candidate outcome. -------
	{
		SSD_Components::DeviceStats stats;
		PlaneProbe bm(nullptr, 100000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		WlProbe wl(&bm, stats);
		const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
		// Nothing posed: every block is unwritten, so none is eligible.
		wl.RunStaticWl(plane);
		check(bm.OngoingEraseCount() == 0,
			"G: with no eligible block the run marks nothing",
			"ongoing erases " + std::to_string(bm.OngoingEraseCount()));
		for (unsigned int b = 0; b < kBlocks; b++) {
			if (bm.MarkedGcWl(b)) {
				check(false, "G: no block was marked as having an ongoing GC/WL episode",
					"block " + std::to_string(b) + " was marked");
				break;
			}
		}
		check(stats.Total_wl_executions == 0,
			"G: and no wear-levelling execution was recorded",
			"executions " + std::to_string(stats.Total_wl_executions));
	}

	// ---- H.  The unfiltered selector's contract is unchanged. --------------
	//          It is garbage collection's victim policy and is not part of this
	//          repair; the filtered form it now delegates through must reproduce
	//          it exactly, including the reversed-index case N-53 cared about.
	{
		PlaneProbe bm(nullptr, 100000, 1, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		for (unsigned int b = 0; b < kBlocks; b++) bm.SetEraseCount(b, 5);
		const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);

		check(bm.GetColdestBlockId(plane) == 0,
			"H: an evenly worn plane resolves to the lowest index",
			"got " + std::to_string(bm.GetColdestBlockId(plane)));

		bm.SetEraseCount(kBlocks - 1, 1);
		check(bm.GetColdestBlockId(plane) == kBlocks - 1,
			"H: the true minimum is named wherever it sits, including the last index",
			"got " + std::to_string(bm.GetColdestBlockId(plane)));

		bm.SetEraseCount(0, 0);
		check(bm.GetColdestBlockId(plane) == 0,
			"H: and a minimum at a LOWER index than the maximum is named without wrapping",
			"got " + std::to_string(bm.GetColdestBlockId(plane)));

		bm.SetEraseCount(3, 0);
		check(bm.GetColdestBlockId(plane) == 0,
			"H: ties still go to the lowest index",
			"got " + std::to_string(bm.GetColdestBlockId(plane)));

		// Ineligible state must not affect the UNFILTERED answer.
		bm.MakeUnwritten(0);
		bm.SetHasOngoingGcWl(0, true);
		check(bm.GetColdestBlockId(plane) == 0,
			"H: the unfiltered selector ignores eligibility entirely, exactly as before");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
