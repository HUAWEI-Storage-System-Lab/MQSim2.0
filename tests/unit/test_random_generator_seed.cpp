// Focused linked test: a seeded generator must depend on its seed.
//
// CMRRandomGenerator was rewritten around std::mt19937_64 while its original
// combined multiple-recursive generator was left in place, commented out.  The
// new engine was constructed from a file-scope constant, and the caller's seed
// was handed to Advance, which moved the old generator's state - state nothing
// returns any more.  Every RandomGenerator, at every seed, produced the
// identical stream.
//
// So the Seed configuration field was accepted and ignored.  Every synthetic
// workload generator and every preconditioning generator in the simulator draws
// through this class, which means any result described as seed-varied, or
// averaged over seeds, was one draw repeated - and a reproducibility check that
// varies the seed could not fail.
//
// The assertions below are deterministic.  Nothing here tests statistical
// quality: the subject is seed propagation, not the distribution.

#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "RandomGenerator.h"
#include "CMRRandomGenerator.h"

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER RandomGenerator stream_depends_on_seed";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// The predetermined seeds this suite uses.  Fixed values, not chosen after
// looking at any output.
const std::vector<int> kSeeds = { 1, 2, 3, 5, 7, 99 };

std::vector<double> stream(int seed, int count = 64)
{
	Utils::RandomGenerator generator(seed);
	std::vector<double> out;
	for (int i = 0; i < count; i++) out.push_back(generator.FloatRandom());
	return out;
}

// The draw a workload actually makes, so the test speaks in the terms the
// defect appeared in rather than only in raw doubles.
std::vector<uint64_t> addresses(int seed, int count = 64)
{
	Utils::RandomGenerator generator(seed);
	std::vector<uint64_t> out;
	for (int i = 0; i < count; i++) out.push_back(generator.UniformUlong(0, 1000000));
	return out;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A. repeatability ----------------------------------------------------
	for (int seed : kSeeds) {
		const std::string at = " at seed " + std::to_string(seed);
		check(stream(seed) == stream(seed), "the same seed gives the same sequence" + at);
		check(addresses(seed) == addresses(seed), "the same seed gives the same addresses" + at);
	}
	check(stream(123) == stream(123), "and at the device default seed, 123");

	// --- B and C. separation, over several predetermined pairs ---------------
	// Every unordered pair of the six seeds, so this is not one lucky pair.
	for (size_t i = 0; i < kSeeds.size(); i++) {
		for (size_t j = i + 1; j < kSeeds.size(); j++) {
			const std::string at = " (" + std::to_string(kSeeds[i]) + " vs "
				+ std::to_string(kSeeds[j]) + ")";
			check(stream(kSeeds[i]) != stream(kSeeds[j]),
			      "different seeds give different sequences" + at);
			check(addresses(kSeeds[i]) != addresses(kSeeds[j]),
			      "and different addresses" + at);
		}
	}

	// Adjacent seeds matter more than distant ones here, because the codebase
	// hands out consecutive seeds: DeviceParameterSet::Seed++ per device, and
	// seed++ per generator inside one synthetic flow.
	{
		std::set<std::vector<double>> distinct;
		const int span = 64;
		for (int seed = 0; seed < span; seed++) distinct.insert(stream(seed, 16));
		check((int)distinct.size() == span,
		      "64 consecutive seeds give 64 distinct streams (got "
		      + std::to_string(distinct.size()) + ")");
	}

	// Negative seeds are deterministic too.  DeviceParameterSet::Seed is an int
	// and nothing rejects a negative value, so the behaviour is stated rather
	// than left to chance.
	{
		check(stream(-7) == stream(-7), "a negative seed repeats exactly");
		check(stream(-7) != stream(7), "a negative seed differs from its positive twin");
	}

	// --- D. instance independence -------------------------------------------
	// Constructing or consuming another generator must not disturb an unrelated
	// one.  A shared or class-static engine would show up here.
	{
		const std::vector<double> reference = stream(5, 32);

		Utils::RandomGenerator subject(5);
		std::vector<double> interleaved;
		for (int i = 0; i < 32; i++) {
			// A fresh generator is built and consumed between every draw.
			Utils::RandomGenerator noise(1000 + i);
			for (int k = 0; k < 3; k++) (void)noise.FloatRandom();
			interleaved.push_back(subject.FloatRandom());
		}
		check(interleaved == reference,
		      "building and consuming other generators does not disturb this one");

		// And two live generators on the same seed stay in step with each other
		// rather than sharing one position.
		Utils::RandomGenerator a(3), b(3);
		bool in_step = true;
		for (int i = 0; i < 32; i++) if (a.FloatRandom() != b.FloatRandom()) in_step = false;
		check(in_step, "two live generators on one seed each keep their own position");
	}

	// --- E. Advance() -------------------------------------------------------
	// The contract is stated in engine draws: Advance(K) is
	// std::mt19937_64::discard(K) on the engine the returned values come from.
	{
		const uint64_t skip = 17;

		Utils::CMRRandomGenerator advanced(42);
		advanced.Advance(skip);

		Utils::CMRRandomGenerator discarded(42);
		discarded.engine.discard(skip);

		bool same = true;
		for (int i = 0; i < 32; i++) {
			if (advanced.NextDouble() != discarded.NextDouble()) same = false;
		}
		check(same, "Advance(K) leaves the engine where discard(K) leaves it");

		// Advancing by zero is a no-op.
		Utils::CMRRandomGenerator zero_advanced(42), untouched(42);
		zero_advanced.Advance(0);
		bool unchanged = true;
		for (int i = 0; i < 16; i++) {
			if (zero_advanced.NextDouble() != untouched.NextDouble()) unchanged = false;
		}
		check(unchanged, "Advance(0) changes nothing");

		// Advancing does move the sequence - otherwise the check above would pass
		// against a generator that ignored Advance entirely, which is exactly the
		// defect being replaced.
		Utils::CMRRandomGenerator moved(42), still(42);
		moved.Advance(skip);
		bool differs = false;
		for (int i = 0; i < 16; i++) {
			if (moved.NextDouble() != still.NextDouble()) differs = true;
		}
		check(differs, "Advance(K) actually moves the sequence");

		// Successive advances compose.
		Utils::CMRRandomGenerator twice(42), once(42);
		twice.Advance(5); twice.Advance(12);
		once.Advance(17);
		bool composes = true;
		for (int i = 0; i < 16; i++) {
			if (twice.NextDouble() != once.NextDouble()) composes = false;
		}
		check(composes, "Advance(5) then Advance(12) equals Advance(17)");

		// Separately: on this standard library, uniform_real_distribution<double>
		// over mt19937_64 consumes exactly one engine draw per value, so skipping
		// K values and advancing by K coincide.  That is a property of the library
		// rather than of this class, so it is checked on its own - if it ever
		// changes, this names it instead of a contract failure appearing elsewhere.
		Utils::CMRRandomGenerator skipped(42);
		for (uint64_t i = 0; i < skip; i++) (void)skipped.NextDouble();
		Utils::CMRRandomGenerator jumped(42);
		jumped.Advance(skip);
		bool one_draw_per_value = true;
		for (int i = 0; i < 16; i++) {
			if (skipped.NextDouble() != jumped.NextDouble()) one_draw_per_value = false;
		}
		check(one_draw_per_value,
		      "this library's uniform_real_distribution<double> consumes one engine draw per value, "
		      "so consuming K values and advancing by K agree");
	}

	// --- the distribution contract callers rely on is unchanged --------------
	{
		bool in_range = true;
		for (double v : stream(3, 4096)) if (v < 0.0 || v >= 1.0) in_range = false;
		check(in_range, "every draw lies in [0, 1)");

		Utils::RandomGenerator generator(5);
		bool bounded = true;
		for (int i = 0; i < 4096; i++) {
			const uint64_t v = generator.UniformUlong(10, 20);
			if (v < 10 || v > 20) bounded = false;
		}
		check(bounded, "UniformUlong stays inside its bounds");
	}

	// --- F. the FTL prerequisite --------------------------------------------
	// The seed FTL preconditioning draws from is asserted by
	// tests/unit/test_ftl_preconditioning_seed.cpp, which holds
	// FTL::preconditioning_seed to its device seed.  It is a separate test
	// because it needs the FTL's own construction closure; the two together are
	// what make preconditioning deterministic.

	std::cout << "  seeds=" << kSeeds.size() << " pairs=" << (kSeeds.size() * (kSeeds.size() - 1)) / 2
	          << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
