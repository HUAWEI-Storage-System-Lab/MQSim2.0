// Focused linked test: the FTL preconditions from a seed it was actually given.
//
// FTL::preconditioning_seed is the seed of every address generator
// PerformPrecondition builds — one per preconditioned stream, taken by
// post-increment at src/ssd/FTL.cpp. It was declared and never assigned:
// not in the constructor's initializer list, not in-class, and nowhere else in
// the translation unit. Reading it is undefined behaviour, so preconditioning
// drew its addresses from whatever the stack happened to hold.
//
// That was inert only because Utils::RandomGenerator ignored its seed. It stops
// being inert the moment the generator honours one, which is why this is the
// prerequisite of that fix rather than a tidy-up after it.
//
// The seed the FTL preconditions from is its own device seed: the constructor's
// `seed` parameter, which StorageSubsystemBuilder supplies as
// DeviceParameterSet::Seed++ so that each device in a multi-device
// configuration differs. Nothing else in the current architecture is a
// candidate — FTL holds no other seed, and inventing a second source would put
// two authorities on one question.
//
// On what this test can and cannot prove: an uninitialized int cannot be
// detected with certainty from inside the language, because reading it is
// undefined rather than defined-to-be-garbage. What is asserted here is the
// post-fix contract — the FTL reports the seed it was constructed with — using
// seed values distinctive enough that matching them by accident is not a
// practical concern. Against the pre-fix code the assertion fails unless the
// stack happens to hold 0x5EED0001 at that offset.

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
	"MQSIM-UNIT-TRIGGER FTL::FTL preconditioning_seed_initialised";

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

// A small but valid geometry; none of it is exercised, because the constructor
// is what is under test.
FTL* makeFtl(const std::string& id, int seed)
{
	return new FTL(id, /*data_cache*/ nullptr,
		/*channel_no*/ 2, /*chipsPerChannel*/ 1, /*die_no_per_chip*/ 1, /*plane_no_per_die*/ 1,
		/*block_no_per_plane*/ 8, /*page_no_per_block*/ 16, /*page_size_in_sectors*/ 8,
		/*avg_flash_read_latency*/ 1000, /*avg_flash_program_latency*/ 10000,
		/*over_provisioning_ratio*/ 0.1, /*max_allowed_block_erase_count*/ 1000, seed,
		newDeviceStats());
}

// Distinctive values: a plausible stack residue is not going to be one of these.
const std::vector<int> kSeeds = { 0x5EED0001, 0x5EED0002, 123, 7 };

// Constructs an FTL, reads the seed it preconditions from, and destroys it.
//
// One at a time, deliberately. Stats::Block_erase_histogram is class-static and
// FTL's constructor and destructor call Stats::InitStats and Stats::ClearStats
// on it, so a second live FTL overwrites the first's allocation and the second
// destructor frees it twice. That is a pre-existing limitation of the current
// architecture - the same shared-class-static family recorded in
// docs/architecture-current.md - and not this test's subject. It costs nothing
// here: the value under test is a pure function of the constructor argument, so
// reading it from one instance at a time proves exactly as much.
int seedReportedFor(const std::string& id, int seed)
{
	FTL* ftl = makeFtl(id, seed);
	const int reported = ftl->PreconditioningSeed();
	delete ftl;
	return reported;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// The FTL preconditions from the seed it was constructed with.
	for (int seed : kSeeds) {
		const int reported = seedReportedFor("test.ftl." + std::to_string(seed), seed);
		check(reported == seed,
		      "an FTL built with seed " + std::to_string(seed) + " preconditions from it (reported "
		      + std::to_string(reported) + ")");
	}

	// The same seed reports the same value and a different seed does not: the
	// value is a function of the argument and of nothing else, so it cannot be
	// carrying construction order or leftover memory.
	{
		const int first = seedReportedFor("test.ftl.a", 0x5EED0001);
		const int again = seedReportedFor("test.ftl.b", 0x5EED0001);
		const int other = seedReportedFor("test.ftl.c", 0x5EED0002);
		check(first == again, "one seed, built twice, reports the same preconditioning seed");
		check(first != other, "a different seed reports a different preconditioning seed");
	}

	// Each device keeps its own: StorageSubsystemBuilder hands out
	// DeviceParameterSet::Seed++ per device, so a shared or class-static seed
	// would make every device in a multi-device configuration precondition
	// identically.
	{
		bool per_device = true;
		for (int i = 0; i < 4; i++) {
			if (seedReportedFor("test.ftl.device_" + std::to_string(i), 200 + i) != 200 + i) {
				per_device = false;
			}
		}
		check(per_device, "four devices seeded 200..203 each report their own seed");
	}

	std::cout << "  seeds_checked=" << kSeeds.size() << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
