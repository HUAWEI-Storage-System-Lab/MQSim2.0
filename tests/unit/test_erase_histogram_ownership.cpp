// Focused linked test: the block erase histogram belongs to one device.
//
// Stats::Block_erase_histogram was a class-static `unsigned int*****`.
// Stats::InitStats allocated it from an FTL's constructor and Stats::ClearStats
// freed it from that FTL's destructor, so the storage was process-global while
// its lifetime was tied to an individual FTL.  Every SplitFTL and JBOF
// configuration with SSD_Device_Count > 1 builds several FTLs that are alive at
// the same time: StorageSubsystemBuilder calls buildSSDDevice in a loop, and
// each call constructs its own FTL.  With two of them,
//
//   * the second construction overwrote the pointer and leaked the first array;
//   * both devices then counted erases into the same bins;
//   * the second destructor freed storage the first had already released.
//
// This test could not have been written before the fix: constructing two FTLs
// and destroying both is exactly what crashed.  It is the reproduction as much
// as it is the regression test.
//
// One FTL at a time is still the shape of the geometry checks that do not need
// two, so that the failure of a two-instance case is unambiguous.

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FTL.h"
#include "Stats.h"
#include "FlashBlockManagerMultiStream.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "../sim/Engine.h"

using SSD_Components::FTL;
using SSD_Components::BlockEraseHistogram;
using SSD_Components::FlashBlockManagerMultiStream;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER Stats block_erase_histogram_is_per_device";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// A device geometry, small enough to be exhaustively checkable.
struct Geometry
{
	unsigned int channels, chips, dies, planes, blocks, pages, max_erase;
};

const Geometry kA{ 2, 1, 1, 2, 8, 16, 6 };
const Geometry kB{ 3, 2, 1, 1, 4, 8, 10 };   // deliberately different in every dimension

// Every FTL records into the counters of the device it belongs to, and in
// production the SSDDevice owns them and outlives its FTL.  This pool stands
// in for that: one DeviceStats per FTL, at a stable address, released only
// when the process ends - so no FTL here can outlive its own counters.
std::vector<std::unique_ptr<SSD_Components::DeviceStats>> stats_pool;

SSD_Components::DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<SSD_Components::DeviceStats>(new SSD_Components::DeviceStats()));
	return *stats_pool.back();
}

FTL* makeFtl(const std::string& id, const Geometry& g, int seed)
{
	return new FTL(id, /*data_cache*/ nullptr, g.channels, g.chips, g.dies, g.planes,
		g.blocks, g.pages, /*page_size_in_sectors*/ 8,
		/*avg_flash_read_latency*/ 1000, /*avg_flash_program_latency*/ 10000,
		/*over_provisioning_ratio*/ 0.1, g.max_erase, seed, newDeviceStats());
}

unsigned int expectedPlanes(const Geometry& g)
{
	return g.channels * g.chips * g.dies * g.planes;
}

// The whole histogram as a flat vector, so two of them can be compared outright.
std::vector<unsigned int> snapshot(const BlockEraseHistogram& h, const Geometry& g)
{
	std::vector<unsigned int> out;
	for (unsigned int c = 0; c < g.channels; c++)
		for (unsigned int chip = 0; chip < g.chips; chip++)
			for (unsigned int d = 0; d < g.dies; d++)
				for (unsigned int p = 0; p < g.planes; p++)
					for (unsigned int e = 0; e < g.max_erase; e++)
						out.push_back(h.BlocksWithEraseCount(c, chip, d, p, e));
	return out;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A. two live instances, and B/C. independent storage and values -------
	{
		FTL* a = makeFtl("test.ftl.a", kA, 1);
		FTL* b = makeFtl("test.ftl.b", kA, 2);
		check(a != nullptr && b != nullptr, "two FTLs are alive at the same time");
		check(&a->EraseHistogram() != &b->EraseHistogram(),
		      "each FTL reports its own histogram object");

		const std::vector<unsigned int> b_before = snapshot(b->EraseHistogram(), kA);

		// Move one block in A from erase count 0 to 1.
		a->EraseHistogram().RecordBlockErased(0, 0, 0, 0, 0, 1);

		check(a->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 1) == 1,
		      "A records the erase it was given");
		check(b->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 1) == 0,
		      "B did not see A's erase");
		check(snapshot(b->EraseHistogram(), kA) == b_before,
		      "no bin of B moved when A was written");

		// Different activity on each: three erases on A, one on B, at the same
		// address, so a shared array would be indistinguishable from either.
		a->EraseHistogram().RecordBlockErased(0, 0, 0, 0, 1, 2);
		a->EraseHistogram().RecordBlockErased(0, 0, 0, 0, 2, 3);
		b->EraseHistogram().RecordBlockErased(0, 0, 0, 0, 0, 1);

		check(a->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 3) == 1,
		      "A's block reached erase count 3");
		check(b->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 3) == 0,
		      "B's did not");
		check(b->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 1) == 1,
		      "B's block is at erase count 1");
		check(snapshot(a->EraseHistogram(), kA) != snapshot(b->EraseHistogram(), kA),
		      "the two histograms differ, as the different activity requires");

		// --- D. destruction order: A first, then B --------------------------
		delete a;
		check(b->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 1) == 1,
		      "destroying A leaves B's histogram intact and readable");
		b->EraseHistogram().RecordBlockErased(0, 0, 0, 0, 1, 2);
		check(b->EraseHistogram().BlocksWithEraseCount(0, 0, 0, 0, 2) == 1,
		      "and B is still writable after A is gone");
		delete b;
	}

	// --- D (reverse). destruction order: B first, then A ---------------------
	{
		FTL* a = makeFtl("test.ftl.rev_a", kA, 3);
		FTL* b = makeFtl("test.ftl.rev_b", kA, 4);
		a->EraseHistogram().RecordBlockErased(1, 0, 0, 1, 0, 1);
		delete b;
		check(a->EraseHistogram().BlocksWithEraseCount(1, 0, 0, 1, 1) == 1,
		      "destroying B leaves A's histogram intact (reverse order)");
		delete a;
	}

	// --- E. different geometry, independently sized -------------------------
	{
		FTL* a = makeFtl("test.ftl.geo_a", kA, 5);
		FTL* b = makeFtl("test.ftl.geo_b", kB, 6);

		check(a->EraseHistogram().PlaneCount() == expectedPlanes(kA),
		      "A's plane count follows A's geometry ("
		      + std::to_string(a->EraseHistogram().PlaneCount()) + " of "
		      + std::to_string(expectedPlanes(kA)) + ")");
		check(b->EraseHistogram().PlaneCount() == expectedPlanes(kB),
		      "B's plane count follows B's geometry ("
		      + std::to_string(b->EraseHistogram().PlaneCount()) + " of "
		      + std::to_string(expectedPlanes(kB)) + ")");
		check(a->EraseHistogram().MaxAllowedBlockEraseCount() == kA.max_erase
		          && b->EraseHistogram().MaxAllowedBlockEraseCount() == kB.max_erase,
		      "each histogram carries its own maximum erase count");
		check(a->EraseHistogram().BinCount() == (std::size_t)expectedPlanes(kA) * kA.max_erase
		          && b->EraseHistogram().BinCount() == (std::size_t)expectedPlanes(kB) * kB.max_erase,
		      "each histogram is sized from its own device alone");

		// An address valid on B but not on A must not reach into A's storage.
		check(a->EraseHistogram().BlocksWithEraseCount(2, 0, 0, 0, 0) == 0,
		      "A reports zero for channel 2, which A does not have");
		a->EraseHistogram().RecordBlockErased(2, 0, 0, 0, 0, 1);
		check(a->EraseHistogram().BlocksWithEraseCount(2, 0, 0, 0, 1) == 0,
		      "and an erase at an address A does not have changes nothing");
		const BlockEraseHistogram pristine(kA.channels, kA.chips, kA.dies, kA.planes,
			kA.blocks, kA.pages, kA.max_erase);
		check(snapshot(a->EraseHistogram(), kA) == snapshot(pristine, kA),
		      "A is still in its initial state after the out-of-range write");

		delete b;
		delete a;
	}

	// --- F. single-device behaviour is what it was ---------------------------
	{
		FTL* only = makeFtl("test.ftl.single", kA, 7);
		const BlockEraseHistogram& h = only->EraseHistogram();

		// Bin 0 of every plane starts at blocks_per_plane * pages_per_block, the
		// value the class-static version seeded.  (That counts pages while an
		// erase moves one block, which is an older inconsistency preserved here
		// deliberately - see the stabilization notes.)
		bool seeded = true;
		for (unsigned int c = 0; c < kA.channels; c++)
			for (unsigned int p = 0; p < kA.planes; p++)
				if (h.BlocksWithEraseCount(c, 0, 0, p, 0) != kA.blocks * kA.pages) seeded = false;
		check(seeded, "every plane's bin 0 starts at blocks_per_plane * pages_per_block");

		bool rest_zero = true;
		for (unsigned int c = 0; c < kA.channels; c++)
			for (unsigned int p = 0; p < kA.planes; p++)
				for (unsigned int e = 1; e < kA.max_erase; e++)
					if (h.BlocksWithEraseCount(c, 0, 0, p, e) != 0) rest_zero = false;
		check(rest_zero, "and every other bin starts at zero");

		// The production writer is FlashBlockManagerBase::AddErasedBlockToPool,
		// reached through the same non-owning pointer the builder attaches.
		FlashBlockManagerMultiStream manager(
			/*gc_and_wl_unit*/ nullptr, kA.max_erase, /*streams*/ 1,
			kA.channels, kA.chips, kA.dies, kA.planes, kA.blocks, kA.pages);
		check(!manager.HasEraseHistogram(),
		      "a manager with no device attached has no histogram");
		manager.SetEraseHistogram(&only->EraseHistogram());
		check(manager.HasEraseHistogram(), "attaching a device's histogram takes effect");

		delete only;
	}

	std::cout << "  geometry_a_planes=" << expectedPlanes(kA)
	          << " geometry_b_planes=" << expectedPlanes(kB) << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
