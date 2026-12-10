#ifndef CMR_RANDOM_GENERATOR_H
#define CMR_RANDOM_GENERATOR_H

#include <cmath>
#include <cstdint>
#include <random>

namespace Utils
{
	// std::uniform_real_distribution<double> over std::mt19937_64 is
	// documented as returning a value in the half-open interval [0, 1), but
	// at least one standard library (libc++; see
	// docs/CROSS_PLATFORM_RNG_INVESTIGATION.md) has no guard against the
	// raw 64-bit engine draws that round up to exactly 2^64 when converted
	// to double. Under round-to-nearest-even, that is not only
	// UINT64_MAX: every raw draw in [2^64-1024, 2^64-1] (the top 1024 of
	// 2^64 possible values, confirmed by direct computation, not assumed)
	// rounds to 2^64, producing a result of exactly 1.0. A free function,
	// not a private method of CMRRandomGenerator, so this exact boundary
	// case can be pinned by a test directly, without needing billions of
	// real draws to reach a raw input that triggers it.
	//
	// This operates on the resulting double, not on the raw engine draw --
	// it therefore clamps every one of those 1024 raw inputs identically,
	// with no need to enumerate them. Every value already strictly below
	// 1.0 (i.e. every other raw draw) is returned completely unchanged --
	// this clamps only the single invalid output value (1.0 itself,
	// however many raw inputs produce it), it does not alter the sequence
	// otherwise, and it does not touch how engine draws are converted to a
	// double in the first place.
	inline double ClampToHalfOpenUnitInterval(double value)
	{
		return (value < 1.0) ? value : std::nextafter(1.0, 0.0);
	}

	// The engine every random value in the simulator is drawn through.
	//
	// The name is historical: this class once held a combined multiple-recursive
	// generator, whose state, constants and jump-ahead machinery were left in
	// place, disabled, after std::mt19937_64 replaced it.  While both were
	// present it was not visible which one produced returned values - and the
	// one that did was seeded from a file-scope constant, so the caller's seed
	// reached only the dead one.  Only the live engine remains.
	class CMRRandomGenerator
	{
		public:
			// The seed determines the sequence.  Two generators built with the
			// same seed return the same values; two built with different seeds do
			// not.  Nothing is drawn from a file-scope constant, from the clock, or
			// from std::random_device, and no state is shared between instances.
			explicit CMRRandomGenerator(uint64_t seed);

			// Advance the sequence by `steps` draws of the engine, which is exactly
			// std::mt19937_64::discard.  The contract is stated in engine draws
			// rather than in NextDouble values because how many draws a distribution
			// consumes per value is a property of the standard library, not of this
			// class; the test pins both and reports which one moved if they ever
			// diverge.
			void Advance(uint64_t steps);

			// The next value, uniform in [0, 1).
			double NextDouble();

			// Public so a test can compare Advance against discard directly.  No
			// production code outside this class touches either member.
			std::mt19937_64 engine;
			std::uniform_real_distribution<double> dist;
	};
}

#endif // !CMR_RANDOM_GENERATOR_H
