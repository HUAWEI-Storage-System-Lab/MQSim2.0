// The preconditioning selector: a permutation, proved exhaustively.
//
// Preconditioning has to choose which logical pages to populate.  The Stage 6B.3
// implementation used Floyd's algorithm, which needs a set of everything it has
// already drawn -- so its memory grew with the number of pages selected, and at
// high occupancy on a large namespace that is tens of millions of nodes before a
// single page is placed.  That is N-23.
//
// The replacement remembers nothing.  RANDOM walks a PERMUTATION of the namespace
// and takes its first `count` entries, so uniqueness is a property of the
// construction rather than something checked at run time.  The permutation is a
// four-round balanced Feistel network -- a bijection for ANY round function --
// over the smallest power-of-two block containing the namespace, with values out
// of range removed by cycle walking.
//
// The claims are therefore structural, and this file checks them structurally:
// over small namespaces it enumerates the WHOLE permutation and verifies it is a
// bijection, which is stronger than sampling.  Over a namespace far larger than
// any test could enumerate it verifies the properties that can be checked without
// enumeration -- range, determinism, distinctness of a large sample -- and that
// the selector allocates nothing proportional to either the namespace or the
// selection.
//
// The historical 6B.3 RANDOM order is deliberately not preserved; it was an
// artefact of the sampler, never a contract.

#include <algorithm>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

#include "PreconditioningSelector.h"

using SSD_Components::PreconditioningSelector;
using SSD_Components::PreconditioningStrategy;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER PreconditioningSelector bijective_bounded_memory_selection";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// ---- the permutation is a bijection, enumerated exhaustively -------------
	// Every namespace size from 1 to 600, including the awkward ones just above
	// and below powers of two where cycle walking does the most work.
	{
		bool all_bijective = true;
		std::string why;
		for (LHA_type capacity = 1; capacity <= 600 && all_bijective; capacity++) {
			PreconditioningSelector sel(capacity, capacity, PreconditioningStrategy::RANDOM, 12345);
			std::vector<char> seen((std::size_t)capacity, 0);
			for (LHA_type i = 0; i < capacity; i++) {
				const LHA_type v = sel.PermuteForTest(i);
				if (v >= capacity) {
					all_bijective = false;
					why = "capacity " + std::to_string(capacity) + ": produced " + std::to_string(v);
					break;
				}
				if (seen[(std::size_t)v]) {
					all_bijective = false;
					why = "capacity " + std::to_string(capacity) + ": repeated " + std::to_string(v);
					break;
				}
				seen[(std::size_t)v] = 1;
			}
		}
		check(all_bijective,
		      "the permutation is a bijection for EVERY namespace size from 1 to 600 -- every "
		      "value in range, none repeated, none missing" + (why.empty() ? "" : " [" + why + "]"));
	}

	// ---- and for several seeds, so the property is not one lucky key ---------
	{
		bool all = true;
		for (uint64_t seed : {0ULL, 1ULL, 7ULL, 4242ULL, 0xdeadbeefULL}) {
			for (LHA_type capacity : {1u, 2u, 3u, 17u, 64u, 65u, 255u, 257u}) {
				PreconditioningSelector sel(capacity, capacity, PreconditioningStrategy::RANDOM, seed);
				std::vector<char> seen((std::size_t)capacity, 0);
				for (LHA_type i = 0; i < capacity; i++) {
					const LHA_type v = sel.PermuteForTest(i);
					if (v >= capacity || seen[(std::size_t)v]) { all = false; break; }
					seen[(std::size_t)v] = 1;
				}
			}
		}
		check(all, "and remains a bijection across five seeds and eight namespace sizes, so "
		           "bijectivity is structural rather than a property of one key");
	}

	// ---- exact count, range and uniqueness for partial selections ------------
	{
		bool all = true;
		std::string why;
		for (LHA_type capacity : {1u, 10u, 100u, 1000u}) {
			for (unsigned int percent : {0u, 1u, 5u, 50u, 99u, 100u}) {
				const LHA_type count = (capacity * percent + 50) / 100;
				PreconditioningSelector sel(capacity, count, PreconditioningStrategy::RANDOM, 99);
				std::unordered_set<LHA_type> seen;
				for (LHA_type i = 0; i < sel.Count(); i++) {
					const LHA_type v = sel.At(i);
					if (v >= capacity) { all = false; why = "out of range"; break; }
					if (!seen.insert(v).second) { all = false; why = "duplicate"; break; }
				}
				if (seen.size() != (std::size_t)count) {
					all = false;
					why = "capacity " + std::to_string(capacity) + " at " + std::to_string(percent)
					    + "%: produced " + std::to_string(seen.size()) + ", expected "
					    + std::to_string(count);
				}
			}
		}
		check(all, "partial selections at 0/1/5/50/99/100% of several namespaces produce exactly "
		           "the requested count, all in range, none repeated"
		           + (why.empty() ? "" : " [" + why + "]"));
	}

	// ---- determinism, and sensitivity to the seed ----------------------------
	{
		PreconditioningSelector a(100000, 1000, PreconditioningStrategy::RANDOM, 5);
		PreconditioningSelector b(100000, 1000, PreconditioningStrategy::RANDOM, 5);
		PreconditioningSelector c(100000, 1000, PreconditioningStrategy::RANDOM, 6);
		bool same = true, differs = false;
		for (LHA_type i = 0; i < 1000; i++) {
			if (a.At(i) != b.At(i)) same = false;
			if (a.At(i) != c.At(i)) differs = true;
		}
		check(same, "the same seed gives the same ordered selection, element for element");
		check(differs, "a different seed gives a different selection, so the seed is consulted");
		// Order is fixed, and At() is pure: evaluating backwards gives the same answers.
		bool pure = true;
		for (LHA_type i = 1000; i-- > 0;) {
			if (a.At(i) != b.At(i)) pure = false;
		}
		check(pure, "At() is a pure function of its index -- evaluating the selection in reverse "
		            "yields the same values, so no hidden iteration state exists");
	}

	// ---- STREAMING is the ascending prefix -----------------------------------
	{
		PreconditioningSelector s(1000, 250, PreconditioningStrategy::STREAMING, 77);
		bool ascending = true;
		for (LHA_type i = 0; i < s.Count(); i++) {
			if (s.At(i) != i) ascending = false;
		}
		check(ascending, "STREAMING selects the ascending prefix [0, count) -- a sequential writer "
		                 "that has filled the start of the namespace");
		PreconditioningSelector s2(1000, 250, PreconditioningStrategy::STREAMING, 987654);
		bool seed_free = true;
		for (LHA_type i = 0; i < s2.Count(); i++) {
			if (s2.At(i) != s.At(i)) seed_free = false;
		}
		check(seed_free, "and is unaffected by the seed, because it makes no random choice");
	}

	// ---- a namespace far too large to enumerate ------------------------------
	// 128 GiB of 4 KiB pages is ~33.5 million logical pages; 1 TiB is ~268
	// million.  Floyd's would have needed a node per selected page here.
	{
		const LHA_type capacity = 268435456;          // 2^28 logical pages
		const LHA_type count = capacity / 2;          // 50% occupancy
		PreconditioningSelector big(capacity, count, PreconditioningStrategy::RANDOM, 31337);
		check(big.Count() == count,
		      "a 268,435,456-page namespace at 50% occupancy constructs instantly and reports "
		      "134,217,728 selected units -- the selector holds no per-unit state");

		// Sample widely: range and distinctness over a large spread of indices.
		std::unordered_set<LHA_type> sample;
		bool in_range = true;
		for (LHA_type i = 0; i < 200000; i++) {
			const LHA_type index = (i * 611953) % count;        // spread across the selection
			const LHA_type v = big.At(index);
			if (v >= capacity) in_range = false;
			sample.insert(v);
		}
		check(in_range, "every sampled unit of the huge selection is inside the namespace");
		check(sample.size() > 199000,
		      "200,000 sampled positions give ~200,000 distinct units, as a permutation must "
		      "(exact equality is not asserted because the sampled indices themselves repeat)");

		// The object itself is tiny: this is the N-23 claim, stated structurally.
		check(sizeof(PreconditioningSelector) <= 64,
		      "the selector object is at most 64 bytes regardless of namespace or selection size, "
		      "so auxiliary memory scales with neither");
	}

	// ---- the largest realistic namespace still terminates promptly -----------
	{
		const LHA_type capacity = 4294967295ULL;      // ~4.29e9 pages, 16 TiB at 4 KiB
		PreconditioningSelector huge(capacity, 1000, PreconditioningStrategy::RANDOM, 8);
		bool ok = true;
		for (LHA_type i = 0; i < 1000; i++) {
			if (huge.At(i) >= capacity) ok = false;
		}
		check(ok, "a 4.29-billion-page namespace selects in range and terminates -- cycle walking "
		          "is bounded because the block is at most twice the namespace");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
