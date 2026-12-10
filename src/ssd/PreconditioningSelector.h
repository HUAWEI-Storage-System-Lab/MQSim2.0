#ifndef PRECONDITIONINGSELECTOR_H
#define PRECONDITIONINGSELECTOR_H

#include <cstdint>

#include "SSD_Defs.h"

namespace SSD_Components
{
	/* Deterministic selection of the logical pages preconditioning populates.
	 *
	 * The contract, for a given (capacity, target count, strategy, seed):
	 *
	 *   - exactly `count` units are produced;
	 *   - every unit lies in [0, capacity);
	 *   - no unit is produced twice;
	 *   - the ORDER is fixed, so the same inputs give the same sequence;
	 *   - it terminates;
	 *   - auxiliary memory is O(1).
	 *
	 * That last property is the point, and it is why this replaces the Floyd's
	 * sampler Stage 6B.3 used.  Floyd's needs a set of the drawn elements, so its
	 * memory grows with the number of pages selected -- at high occupancy on a
	 * large namespace that is tens of millions of nodes before a single page is
	 * placed (N-23).  Nothing here records what it has already produced.
	 *
	 * HOW UNIQUENESS IS GUARANTEED WITHOUT REMEMBERING ANYTHING.  RANDOM walks a
	 * PERMUTATION of [0, capacity) and takes its first `count` entries.  A
	 * permutation cannot repeat a value, so uniqueness is a property of the
	 * construction rather than something checked at run time.
	 *
	 * The permutation is a four-round balanced Feistel network keyed by the seed.
	 * A Feistel network is a bijection on its block for ANY round function -- that
	 * is the structural fact the whole scheme rests on, and it does not depend on
	 * the round function being a good hash.  The block is the smallest power of
	 * two at or above `capacity`, so the network permutes [0, 2^bits).  Values at
	 * or above `capacity` are removed by CYCLE WALKING: re-apply the permutation
	 * until the result is in range.  Cycle walking preserves bijectivity on the
	 * restricted domain, which is the standard construction for format-preserving
	 * permutation of a non-power-of-two range.
	 *
	 * The historical Stage 6B.3 RANDOM order is deliberately NOT preserved.  It
	 * was an artefact of the sampler, never a contract; what is preserved is
	 * occupancy, uniqueness, range, determinism and reproducibility.
	 */
	enum class PreconditioningStrategy { STREAMING, RANDOM };

	class PreconditioningSelector
	{
	public:
		PreconditioningSelector(LHA_type capacity, LHA_type count,
			PreconditioningStrategy strategy, uint64_t seed);

		/* The i-th logical unit of the selection, 0 <= i < Count().  A pure
		 * function of the constructor arguments and i: callers may evaluate it in
		 * any order, more than once, or not at all, and it costs no memory. */
		LHA_type At(LHA_type index) const;

		LHA_type Count() const { return count_; }
		LHA_type Capacity() const { return capacity_; }
		PreconditioningStrategy Strategy() const { return strategy_; }

		/* Exposed for the selector's own tests: the underlying permutation of
		 * [0, capacity).  At() is this for RANDOM and the identity for STREAMING. */
		LHA_type PermuteForTest(LHA_type index) const { return permute(index); }

	private:
		LHA_type capacity_;
		LHA_type count_;
		PreconditioningStrategy strategy_;
		uint64_t seed_;
		unsigned int half_bits_;   // each Feistel half; block is 2 * half_bits_
		uint64_t half_mask_;

		LHA_type permute(LHA_type index) const;
		uint64_t feistel(uint64_t value) const;
		static uint64_t round_function(uint64_t value, uint64_t key);
	};
}

#endif // !PRECONDITIONINGSELECTOR_H
