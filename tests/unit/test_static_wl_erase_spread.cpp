// The static wear-levelling trigger is an ERASE-COUNT spread, not a block distance.
//
// N-53.  `FlashBlockManagerBase::GetMinMaxEraseDifference` finds the least- and
// most-erased blocks of a plane and then returned
//
//     max_erased_block - min_erased_block
//
// where both variables are block INDICES.  The number it produced answered "how
// far apart are these two blocks in the plane", which is not a wear quantity at
// all, and it is the sole input to `GCAndWLUnitBase::checkStaticWlRequired`,
// which compares it against `Static_Wearleveling_Threshold` -- a count of erase
// cycles.
//
// The contract is fixed by the repository, not by the function's name:
// `GetGlobalEraseCountSpread` implements the same metric device-wide and
// documents itself as "max(Erase_count) - min(Erase_count)"; `GetColdestBlockId`
// is the separate function that legitimately returns an index; and the caller
// compares the result to a threshold in erase cycles.
//
// WHAT THE WRONG EXPRESSION DID, in both directions:
//
//   * FALSE POSITIVE.  A plane whose blocks are evenly worn still has a
//     most-erased block at some index.  Put it 150 blocks away from the
//     least-erased one and the trigger fires at a true spread of 1.
//   * FALSE POSITIVE BY WRAP.  Both operands are unsigned.  When the most-erased
//     block sits at a LOWER index than the least-erased one the subtraction
//     wraps, and the huge result clears any threshold.  This needs no large
//     plane: three blocks are enough.  Without a wrap the erroneous value is
//     bounded by blocksPerPlane - 1, but the wrap removes that ceiling, so no
//     geometry is safe.
//   * FALSE NEGATIVE.  A plane with a genuine 500-erase spread between two
//     adjacent blocks returns 1, and static wear levelling never runs.
//
// WHAT THIS TEST PINS.  The returned value by exact arithmetic (A, B, E), the
// decision the production trigger makes either side of the threshold and on it
// (C, D, G), and that the repair moved only the number -- `GetColdestBlockId`
// still names the same victim (F).  Both the spread and the trigger are called
// on the REAL production objects through the smallest subclasses that can pose
// a plane state and reach a protected member.
//
// It also carries the POSITIVE oracle: static wear levelling must still run
// when the true erase spread crosses the threshold, must select the true
// coldest block, and must mark the bookkeeping for that exact block.  N-53
// removes spurious triggers; it does not disable the feature.  That oracle lives
// here because N-46 -- the builder dropping the configured
// `Static_Wearleveling_Threshold` -- means no system fixture can currently ask
// for a threshold the workload can actually reach.
//
// NOT COVERED HERE, and why.  `runStaticWearleveling` continues into
// `address_mapping_unit->SetBarrierForAccessingPhysicalBlock` and the transaction
// path, which need a mapping unit, a TSU and a running engine.  This test drives
// it as far as the bookkeeping and stops there deliberately, by leaving an
// ongoing user read on the candidate so `CanExecuteGcWl` returns false.  The
// erase-completion half is `test_gc_erase_completion_invariant`'s subject.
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
	"MQSIM-UNIT-TRIGGER FlashBlockManagerBase::GetMinMaxEraseDifference "
	"spread_is_measured_in_erase_counts";

// One plane, so a single plane address names the whole state under test.
const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1, kPages = 16;
const unsigned int kThreshold = 100;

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

// Poses a plane state and reads back what the production code will see.
class PlaneProbe : public SSD_Components::FlashBlockManagerMultiStream
{
public:
	using FlashBlockManagerMultiStream::FlashBlockManagerMultiStream;

	void SetEraseCounts(const std::vector<unsigned int>& counts)
	{
		for (unsigned int i = 0; i < counts.size(); i++) {
			plane_manager[0][0][0][0].Blocks[i].Erase_count = counts[i];
		}
	}
	void SetOngoingUserRead(unsigned int block, unsigned int n)
	{
		plane_manager[0][0][0][0].Blocks[block].Ongoing_user_read_count = n;
	}
	// Every page programmed, none free.  A static-WL victim must be in this state:
	// the migration exists to move cold DATA, and a block that still has free pages
	// is either a write frontier or has never been written, so it carries nothing.
	void MakeFullyWritten(unsigned int block)
	{
		plane_manager[0][0][0][0].Blocks[block].Current_page_write_index = (flash_page_ID_type)pagesPerBlock;
	}
	bool HasOngoingErase(unsigned int block) const
	{
		const auto& s = plane_manager[0][0][0][0].Ongoing_erase_operations;
		return s.find(block) != s.end();
	}
	std::size_t OngoingEraseCount() const
	{
		return plane_manager[0][0][0][0].Ongoing_erase_operations.size();
	}
};

// Reaches the real protected trigger and the real migration entry point.
class WlProbe : public GCAndWLUnitBase
{
public:
	WlProbe(SSD_Components::FlashBlockManagerBase* fbm, SSD_Components::DeviceStats& stats,
	        unsigned int blocks, unsigned int threshold)
		: GCAndWLUnitBase("n53.static.wl", nullptr, fbm, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  /*gc_threshold*/ 0.05, /*preemptible_gc_enabled*/ false,
		                  /*gc_hard_threshold*/ 0.005,
		                  kChannels, kChips, kDies, kPlanes, blocks, kPages,
		                  /*sector_no_per_page*/ 8, /*use_copyback*/ false,
		                  /*rho*/ 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  /*dynamic_wearleveling_enabled*/ false,
		                  /*static_wearleveling_enabled*/ true,
		                  threshold, /*seed*/ 1, stats) {}

	bool TriggerFires(const PhysicalPageAddress& a) { return checkStaticWlRequired(a); }
	void RunStaticWl(const PhysicalPageAddress& a) { runStaticWearleveling(a); }

	bool GCIsInUrgentMode(const NVM::FlashMemory::FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override {}
};

// One plane posed with `counts`; reports what the production code computes.
struct Observation
{
	unsigned int spread;
	bool trigger;
	unsigned int coldest;
};

Observation observe(const std::vector<unsigned int>& counts, unsigned int threshold = kThreshold)
{
	SSD_Components::DeviceStats stats;
	const unsigned int blocks = (unsigned int)counts.size();
	PlaneProbe bm(/*gc_and_wl_unit*/ nullptr, /*max_allowed_block_erase_count*/ 100000,
	              /*total_concurrent_streams_no*/ 1,
	              kChannels, kChips, kDies, kPlanes, blocks, kPages);
	bm.SetEraseCounts(counts);
	WlProbe wl(&bm, stats, blocks, threshold);

	const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);
	Observation o;
	o.spread = bm.GetMinMaxEraseDifference(plane);
	o.trigger = wl.TriggerFires(plane);
	o.coldest = bm.GetColdestBlockId(plane);
	return o;
}

// The true spread, computed independently of the function under test.
unsigned int trueSpread(const std::vector<unsigned int>& c)
{
	unsigned int lo = c[0], hi = c[0];
	for (unsigned int v : c) { if (v < lo) lo = v; if (v > hi) hi = v; }
	return hi - lo;
}

unsigned int trueColdest(const std::vector<unsigned int>& c)
{
	unsigned int m = 0;
	for (unsigned int i = 1; i < c.size(); i++) { if (c[i] < c[m]) m = i; }
	return m;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  Exact spread, min and max at unrelated indices. ----------------
	{
		std::vector<unsigned int> c(8, 10);
		c[5] = 13;
		const Observation o = observe(c);
		check(o.spread == 3,
			"A: eight blocks at 10 erases with one at 13 gives a spread of exactly 3",
			"spread " + std::to_string(o.spread) + ", expected 3 (the index distance is 5)");
	}

	// ---- B.  Reversed index order must not wrap. ----------------------------
	{
		// Three blocks is the smallest plane this manager will build.  The
		// most-erased block is index 0 and the least-erased is index 2, so the
		// old expression computed 0u - 2u.
		const std::vector<unsigned int> c{5, 5, 0};
		const Observation o = observe(c);
		check(o.spread == 5,
			"B: the most-erased block at a LOWER index than the least-erased one "
			"still gives the true spread, 5",
			"spread " + std::to_string(o.spread));
		check(o.spread < 1000000u,
			"B: the unsigned subtraction does not wrap -- three blocks are enough to "
			"wrap the old expression, so no geometry was safe from it",
			"spread " + std::to_string(o.spread));
	}

	// ---- C.  False positive: evenly worn plane, distant indices. ------------
	{
		std::vector<unsigned int> c(200, 1);
		c[150] = 2;                       // true spread 1; index distance 150
		const Observation o = observe(c);
		check(trueSpread(c) == 1 && o.spread == 1,
			"C: a 200-block plane worn to within one erase has a spread of 1, "
			"whatever the distance between the two blocks",
			"spread " + std::to_string(o.spread));
		check(!o.trigger,
			"C: static wear levelling does NOT run at a true spread of 1 against a "
			"threshold of 100, even though the blocks are 150 apart");
	}

	// ---- D.  False negative: real wear between adjacent blocks. -------------
	{
		std::vector<unsigned int> c(64, 0);
		c[1] = 500;                       // true spread 500; index distance 1
		const Observation o = observe(c);
		check(o.spread == 500,
			"D: a 500-erase gap between two ADJACENT blocks is a spread of 500",
			"spread " + std::to_string(o.spread));
		check(o.trigger,
			"D: static wear levelling DOES run at a true spread of 500 against a "
			"threshold of 100, though the blocks are one apart");
	}

	// ---- E.  Equal wear is zero spread. -------------------------------------
	{
		const std::vector<unsigned int> c(8, 7);
		const Observation o = observe(c);
		check(o.spread == 0,
			"E: a plane whose blocks are all equally worn has a spread of zero");
		check(!o.trigger,
			"E: and static wear levelling does not run on it");
	}

	// ---- F.  The victim is unchanged. ---------------------------------------
	// The repair touched the returned number only.  GetColdestBlockId selects
	// the migration victim and must still name the same block in every state
	// above, including the one that used to wrap.
	{
		const std::vector<std::vector<unsigned int>> states = {
			std::vector<unsigned int>(8, 7),
			{5, 5, 0},
			{10, 10, 10, 10, 10, 13, 10, 10},
		};
		bool all = true;
		for (const auto& c : states) {
			const Observation o = observe(c);
			if (o.coldest != trueColdest(c)) { all = false; }
		}
		check(all,
			"F: GetColdestBlockId still names the true coldest block in every state, "
			"including the one the old expression wrapped on");
	}

	// ---- G.  The boundary is inclusive. -------------------------------------
	// checkStaticWlRequired compares with `>=`, so a spread exactly equal to the
	// threshold must run.  This pins the comparison as well as the value.
	{
		std::vector<unsigned int> c(64, 0);
		c[1] = kThreshold;                // true spread == threshold exactly
		const Observation o = observe(c);
		check(o.spread == kThreshold,
			"G: a true spread of exactly the threshold is reported as exactly the threshold",
			"spread " + std::to_string(o.spread));
		check(o.trigger,
			"G: a spread exactly equal to the threshold RUNS static wear levelling -- "
			"the production comparison is >=, not >");

		c[1] = kThreshold - 1;
		const Observation below = observe(c);
		check(!below.trigger,
			"G: one erase below the threshold does not run it");
	}

	// ---- POSITIVE ORACLE.  The feature still works. -------------------------
	// Three thresholds against one worn plane, then the migration itself.
	{
		// 64 blocks worn to 150 erases, with block 50 left at 0: a true spread of
		// 150.  Block 50 is far from the write frontiers the manager allocates at
		// construction, so it is a legitimate candidate.
		//
		// It is also posed FULLY WRITTEN below, because a victim must hold data to
		// be worth moving.  That was not stated when this case was written -- the
		// selector took the coldest block of the plane whatever state it was in, so
		// an unwritten block was accepted here and, on a real device, on every
		// trigger.  Victim eligibility now requires a block with no free page, which
		// is what a cold-data block looks like; posing one is what makes this case
		// a test of the feature rather than of the defect.
		std::vector<unsigned int> c(64, 150);
		const unsigned int kColdest = 50;
		c[kColdest] = 0;

		check(!observe(c, 200).trigger,
			"positive oracle: true spread 150 BELOW a threshold of 200 -- no static WL");
		check(observe(c, 150).trigger,
			"positive oracle: true spread 150 EXACTLY AT a threshold of 150 -- static WL runs");
		check(observe(c, 100).trigger,
			"positive oracle: true spread 150 ABOVE a threshold of 100 -- static WL runs");

		SSD_Components::DeviceStats stats;
		PlaneProbe bm(nullptr, 100000, 1, kChannels, kChips, kDies, kPlanes, 64, kPages);
		bm.SetEraseCounts(c);
		bm.MakeFullyWritten(kColdest);
		WlProbe wl(&bm, stats, 64, kThreshold);
		const PhysicalPageAddress plane(0, 0, 0, 0, 0, 0);

		check(bm.GetColdestBlockId(plane) == kColdest,
			"positive oracle: the victim selected is the true coldest block, 50",
			"selected " + std::to_string(bm.GetColdestBlockId(plane)));

		// An outstanding user read keeps CanExecuteGcWl false, so the migration
		// stops after its bookkeeping rather than reaching the mapping unit.
		bm.SetOngoingUserRead(kColdest, 1);
		check(wl.TriggerFires(plane),
			"positive oracle: the trigger fires on this plane");
		wl.RunStaticWl(plane);

		PhysicalPageAddress victim(0, 0, 0, 0, kColdest, 0);
		check(bm.BlockHasOngoingGcWl(victim),
			"positive oracle: the migration marked block 50 as having an ongoing GC/WL episode");
		check(bm.HasOngoingErase(kColdest) && bm.OngoingEraseCount() == 1,
			"positive oracle: exactly one erase was registered, and it is block 50's",
			"registered " + std::to_string(bm.OngoingEraseCount()));

		PhysicalPageAddress other(0, 0, 0, 0, kColdest + 1, 0);
		check(!bm.BlockHasOngoingGcWl(other),
			"positive oracle: no neighbouring block was marked -- the address carried "
			"through the migration is the candidate's own (N-44's subject)");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
