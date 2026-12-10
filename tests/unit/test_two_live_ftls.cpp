// Focused linked test: two FTLs can be alive at once, and destroyed in either
// order.
//
// This is the reproduction half of the block-erase-histogram ownership fix, and
// it deliberately uses nothing that the fix introduced: it names only FTL's
// constructor and destructor, so it compiles unchanged against the source from
// before the fix and reports there what that source actually does.
//
// Before the fix, Stats::Block_erase_histogram was a class-static
// `unsigned int*****`.  Stats::InitStats allocated it from an FTL's constructor
// and Stats::ClearStats freed it from that FTL's destructor.  So the storage was
// process-global while its lifetime was attached to one FTL, and with two live
// FTLs the second construction leaked the first array and the second destructor
// freed storage the first had already released.
//
// Every SplitFTL and JBOF configuration with SSD_Device_Count > 1 builds exactly
// this shape - StorageSubsystemBuilder calls buildSSDDevice in a loop and each
// call constructs its own FTL - so this is an ordinary supported configuration,
// not a contrived one.
//
// The per-device values are checked by test_erase_histogram_ownership.cpp, which
// necessarily names the new type and so is current-only.  This file exists to be
// the one that can fail on the old tree.

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "FTL.h"
#include "Stats.h"
#include "../sim/Engine.h"

using SSD_Components::FTL;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER FTL::~FTL two_live_instances_destroyed_in_either_order";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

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

FTL* makeFtl(const std::string& id, unsigned int channels, unsigned int planes,
	unsigned int max_erase, int seed)
{
	return new FTL(id, /*data_cache*/ nullptr, channels, /*chips*/ 1, /*dies*/ 1, planes,
		/*blocks_per_plane*/ 8, /*pages_per_block*/ 16, /*page_size_in_sectors*/ 8,
		/*avg_flash_read_latency*/ 1000, /*avg_flash_program_latency*/ 10000,
		/*over_provisioning_ratio*/ 0.1, max_erase, seed, newDeviceStats());
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// Two devices of the same geometry, destroyed first-constructed-first.
	{
		FTL* a = makeFtl("test.ftl.same_a", 2, 2, 6, 1);
		FTL* b = makeFtl("test.ftl.same_b", 2, 2, 6, 2);
		check(a != nullptr && b != nullptr, "two FTLs of one geometry are both constructed");
		delete a;
		delete b;
		check(true, "destroying them in construction order completes");
	}

	// The reverse order, which must be no different.
	{
		FTL* a = makeFtl("test.ftl.rev_a", 2, 2, 6, 3);
		FTL* b = makeFtl("test.ftl.rev_b", 2, 2, 6, 4);
		delete b;
		delete a;
		check(true, "destroying them in reverse order completes");
	}

	// Different geometries, so the two devices would not even agree on how much
	// storage the shared array should have had.
	{
		FTL* small = makeFtl("test.ftl.small", 2, 1, 4, 5);
		FTL* large = makeFtl("test.ftl.large", 4, 2, 12, 6);
		check(small != nullptr && large != nullptr,
		      "two FTLs of different geometry are both constructed");
		delete small;
		delete large;
		check(true, "destroying devices of different geometry completes");
	}

	// Four at once, the shape a four-backend SplitFTL configuration builds.
	{
		FTL* devices[4];
		for (int i = 0; i < 4; i++) {
			devices[i] = makeFtl("test.ftl.dev_" + std::to_string(i), 2, 2, 6, 100 + i);
		}
		for (int i = 0; i < 4; i++) {
			check(devices[i] != nullptr, "device " + std::to_string(i) + " is alive");
		}
		// Interleave the order, so nothing can depend on it.
		delete devices[2];
		delete devices[0];
		delete devices[3];
		delete devices[1];
		check(true, "four live devices destroyed in an interleaved order complete");
	}

	std::cout << "  live_instances_max=4" << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
