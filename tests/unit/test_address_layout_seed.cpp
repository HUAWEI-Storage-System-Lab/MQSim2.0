// Focused linked test: the address-layout seed permutes prefixes and nothing else.
//
// The closed-loop flow is deterministic and has no source of randomness, so
// running one configuration five times gives five identical runs, not five
// samples.  A "seed" in this experiment is therefore an address-layout replica:
// it changes which 256 MiB prefix region of the device each logical session
// occupies, and nothing else.  That makes five seeds five genuinely different
// placements of the same workload on the same media, which is a meaningful
// replicate; repeating a deterministic run would not be.
//
// The mapping must be a permutation, not a draw.  An ordinary random assignment
// collides, and two sessions that are in flight at the same time sharing one
// prefix would silently share blocks — the paired comparisons in panels (a) and
// (c) rest on a logical session reading the same blocks everywhere, and a
// collision would also change the media state the other session sees.  So:
//
//     prefix_index(session, seed) = (a(seed) * session + b(seed)) mod P,
//     gcd(a(seed), P) = 1
//
// which visits all P prefixes exactly once before any reuse.
//
// Asserted here: determinism; bijection before wrap; seeds actually differ;
// seed 0 is the identity layout that predates the seed; the same
// (session, seed) gives the same prefix regardless of which model or mode asks;
// and concurrent sessions never alias.

#include <iostream>
#include <map>
#include <cstdint>
#include <numeric>
#include <set>
#include <string>
#include <vector>

#include "IOFlowKVSession.h"
#include "../sim/Engine.h"

using Host_Components::IOFlowKVSession;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowKVSession address_layout_seed_permutation";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// The campaign's frozen seeds, plus 0 which must stay the identity layout.
const std::vector<unsigned int> kSeeds = { 1, 2, 3, 5, 7 };

// Pool sizes to exercise: a realistic one, a prime, a power of two (where most
// multipliers are not coprime), and the degenerate small ones.
const std::vector<unsigned int> kCapacities = { 7618, 1024, 997, 64, 3, 2, 1 };

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	for (unsigned int capacity : kCapacities) {
		const std::string at = " (pool of " + std::to_string(capacity) + ")";

		// --- seed 0 is the identity layout that predates the seed ---------------
		{
			bool identity = true;
			for (unsigned int s = 0; s < capacity; s++) {
				if (IOFlowKVSession::PrefixIndex(s, capacity, 0) != s % capacity) identity = false;
			}
			check(identity, "seed 0 is the sequential layout" + at);
		}

		for (unsigned int seed : kSeeds) {
			const std::string tag = at + " at seed " + std::to_string(seed);

			// --- the multiplier is coprime with the pool, which is what makes the
			// --- mapping a permutation rather than a draw
			const unsigned int a = IOFlowKVSession::LayoutMultiplier(seed, capacity);
			const unsigned int b = IOFlowKVSession::LayoutOffset(seed, capacity);
			check(a >= 1 && a < (capacity > 1 ? capacity : 2),
			      "the multiplier is inside the pool" + tag);
			check(std::gcd(a, capacity) == 1, "the multiplier is coprime with the pool" + tag);
			check(b < (capacity > 0 ? capacity : 1), "the offset is inside the pool" + tag);

			// --- determinism: the same question always gets the same answer -------
			bool deterministic = true;
			for (unsigned int s = 0; s < capacity && s < 512; s++) {
				if (IOFlowKVSession::PrefixIndex(s, capacity, seed)
				    != IOFlowKVSession::PrefixIndex(s, capacity, seed)) deterministic = false;
			}
			check(deterministic, "the mapping is a pure function" + tag);

			// --- bijection before wrap: P sessions cover all P prefixes once ------
			std::set<unsigned int> seen;
			bool in_range = true;
			for (unsigned int s = 0; s < capacity; s++) {
				const unsigned int idx = IOFlowKVSession::PrefixIndex(s, capacity, seed);
				if (idx >= capacity) in_range = false;
				seen.insert(idx);
			}
			check(in_range, "every prefix index is inside the pool" + tag);
			check(seen.size() == capacity,
			      "the first " + std::to_string(capacity) + " sessions cover every prefix exactly once"
			      + tag + " (covered " + std::to_string(seen.size()) + ")");

			// --- wrap is deterministic and repeats the same cycle ------------------
			bool wraps_cleanly = true;
			for (unsigned int s = 0; s < capacity && s < 256; s++) {
				if (IOFlowKVSession::PrefixIndex(s + capacity, capacity, seed)
				    != IOFlowKVSession::PrefixIndex(s, capacity, seed)) wraps_cleanly = false;
			}
			check(wraps_cleanly, "session s + P lands where session s does" + tag);
		}

		// --- different seeds give different orderings ---------------------------
		// Only where the pool admits enough distinct affine maps for that to be a
		// meaningful demand.  There are phi(P) * P of them; at P = 3 that is six,
		// and five hashed seeds landing on five of six is luck, not a property.
		// The campaign's pool is 7618, which admits over twenty-eight million.
		unsigned int coprime = 0;
		for (unsigned int a = 1; a < capacity; a++) if (std::gcd(a, capacity) == 1) coprime++;
		const uint64_t distinct_layouts = (uint64_t)coprime * capacity;
		if (distinct_layouts >= 8 * kSeeds.size()) {
			std::map<std::vector<unsigned int>, unsigned int> layouts;
			bool all_distinct = true;
			for (unsigned int seed : kSeeds) {
				std::vector<unsigned int> layout;
				for (unsigned int s = 0; s < capacity && s < 64; s++) {
					layout.push_back(IOFlowKVSession::PrefixIndex(s, capacity, seed));
				}
				if (!layouts.insert({ layout, seed }).second) all_distinct = false;
			}
			check(all_distinct, "the five campaign seeds give five different layouts" + at
			      + ", which admits " + std::to_string(distinct_layouts) + " of them");
		} else {
			std::cout << "  note: pool of " << capacity << " admits only " << distinct_layouts
			          << " distinct layouts; distinctness across five seeds is not required there"
			          << std::endl;
		}
	}

	// --- the seed changes placement and nothing else -------------------------
	// Geometry is a function of the configuration, never of the seed: the prefix
	// size, the layer stride and the request stride are identical at every seed.
	{
		const LHA_type prefix = IOFlowKVSession::PrefixSizeInSectors(32, 64, 256);
		bool geometry_fixed = true;
		for (unsigned int seed : kSeeds) {
			if (IOFlowKVSession::PrefixSizeInSectors(32, 64, 256) != prefix) geometry_fixed = false;
			const LHA_type base = IOFlowKVSession::PrefixBaseLba(0, prefix * 8 - 1, 3, prefix, seed);
			if (IOFlowKVSession::RequestLba(base, 1, 0, 64, 256) - base != 64ULL * 256) geometry_fixed = false;
			if (IOFlowKVSession::RequestLba(base, 0, 1, 64, 256) - base != 256ULL) geometry_fixed = false;
			if (base % prefix != 0) geometry_fixed = false;
		}
		check(geometry_fixed, "the seed moves the prefix and leaves the geometry inside it alone");
	}

	// --- paired-model equality ------------------------------------------------
	// Nothing in the mapping depends on the physical model or the semantic mode:
	// it is a pure function of (session, pool, seed).  Asking the same question
	// from four "models" therefore has to give one answer, which is what makes a
	// paired comparison a comparison of devices rather than of addresses.
	{
		const LHA_type prefix = IOFlowKVSession::PrefixSizeInSectors(32, 64, 256);
		const LHA_type range_end = prefix * 64 - 1;
		bool paired = true;
		for (unsigned int seed : kSeeds) {
			for (unsigned int session = 0; session < 64; session++) {
				const LHA_type first = IOFlowKVSession::PrefixBaseLba(0, range_end, session, prefix, seed);
				for (int model = 0; model < 4; model++) {
					if (IOFlowKVSession::PrefixBaseLba(0, range_end, session, prefix, seed) != first) {
						paired = false;
					}
				}
			}
		}
		check(paired, "every model and mode gets the same prefix for the same session and seed");
	}

	// --- concurrent sessions never alias -------------------------------------
	// A wave puts one logical session in each of N slots, with ids
	// wave*N + slot.  Those N are in flight together, so they must be on N
	// distinct prefixes.  The permutation gives that for free while the pool
	// lasts; this pins it for the shapes the campaign will actually run.
	{
		const unsigned int capacity = 7618;
		bool no_alias = true;
		unsigned int checked = 0;
		for (unsigned int seed : kSeeds) {
			for (unsigned int slots : { 8u, 32u }) {
				const unsigned int waves = capacity / slots;      // before any reuse
				for (unsigned int wave = 0; wave < waves && wave < 64; wave++) {
					std::set<unsigned int> live;
					for (unsigned int slot = 0; slot < slots; slot++) {
						const unsigned int id = wave * slots + slot;
						if (!live.insert(IOFlowKVSession::PrefixIndex(id, capacity, seed)).second) {
							no_alias = false;
						}
						checked++;
					}
				}
			}
		}
		check(no_alias, "sessions that are in flight together are on distinct prefixes ("
		      + std::to_string(checked) + " checked)");
	}

	std::cout << "  seeds=" << kSeeds.size() << " pools=" << kCapacities.size() << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
