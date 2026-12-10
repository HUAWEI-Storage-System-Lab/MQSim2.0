#include "CMRRandomGenerator.h"

namespace Utils
{
	// std::mt19937_64's own initialisation scrambles a scalar seed, so adjacent
	// seeds give unrelated sequences.  That matters here because the simulator
	// hands out consecutive seeds: DeviceParameterSet::Seed++ per device in
	// StorageSubsystemBuilder, and seed++ per generator inside one synthetic flow.
	CMRRandomGenerator::CMRRandomGenerator(uint64_t seed) : engine(seed), dist(0.0, 1.0)
	{
	}

	void CMRRandomGenerator::Advance(uint64_t steps)
	{
		engine.discard(steps);
	}

	double CMRRandomGenerator::NextDouble()
	{
		// See ClampToHalfOpenUnitInterval's own comment in the header: this
		// corrects the single confirmed-reachable out-of-contract value
		// (exactly 1.0) without touching the ordinary conversion itself.
		return ClampToHalfOpenUnitInterval(dist(engine));
	}
}
