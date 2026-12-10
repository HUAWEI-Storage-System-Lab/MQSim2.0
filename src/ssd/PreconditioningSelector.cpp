#include "PreconditioningSelector.h"

#include "../sim/Sim_Defs.h"

namespace SSD_Components
{
	PreconditioningSelector::PreconditioningSelector(LHA_type capacity, LHA_type count,
		PreconditioningStrategy strategy, uint64_t seed)
		: capacity_(capacity), count_(count), strategy_(strategy), seed_(seed)
	{
		if (count_ > capacity_) {
			PRINT_ERROR("Preconditioning cannot select " << count_ << " distinct logical units from a "
				<< "namespace of " << capacity_ << ".")
		}
		/* The Feistel block is the smallest power of two at or above the capacity,
		 * split into two equal halves.  Rounding up at most doubles the domain, so
		 * at least half of it is in range and cycle walking is short. */
		half_bits_ = 1;
		while (((uint64_t)1 << (2 * half_bits_)) < (uint64_t)(capacity_ > 0 ? capacity_ : 1)) {
			half_bits_++;
			if (half_bits_ >= 32) break;   // 64-bit block: larger than any namespace
		}
		half_mask_ = ((uint64_t)1 << half_bits_) - 1;
	}

	uint64_t PreconditioningSelector::round_function(uint64_t value, uint64_t key)
	{
		/* A mixing function, not a cryptographic one.  Feistel gives bijectivity
		 * whatever this returns, so its only job is to scatter; correctness does
		 * not depend on its quality.  This is the SplitMix64 finalizer, keyed. */
		uint64_t x = value + key + 0x9e3779b97f4a7c15ULL;
		x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
		x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
		return x ^ (x >> 31);
	}

	uint64_t PreconditioningSelector::feistel(uint64_t value) const
	{
		uint64_t left = (value >> half_bits_) & half_mask_;
		uint64_t right = value & half_mask_;
		for (unsigned int round = 0; round < 4; round++) {
			const uint64_t key = seed_ + round * 0x100000001b3ULL;
			const uint64_t next_left = right;
			const uint64_t next_right = left ^ (round_function(right, key) & half_mask_);
			left = next_left;
			right = next_right;
		}
		return (left << half_bits_) | right;
	}

	LHA_type PreconditioningSelector::permute(LHA_type index) const
	{
		/* Cycle walking.  The Feistel network is a bijection on [0, 2^(2*half_bits)),
		 * so repeatedly applying it from a starting point visits distinct values and
		 * must eventually land in [0, capacity) -- the orbit through `index` is a
		 * cycle of the permutation, and at least one element of every cycle is in
		 * range because the in-range values are themselves permuted among the
		 * cycles.  Distinct starting points in range therefore yield distinct
		 * results, which is what makes the selection duplicate-free.
		 *
		 * The bound is the block size: a bijection cannot revisit a value before
		 * closing its cycle.  It is asserted rather than assumed, because a silent
		 * infinite loop here would be indistinguishable from a slow simulation. */
		const uint64_t block = (uint64_t)1 << (2 * half_bits_);
		uint64_t value = (uint64_t)index;
		for (uint64_t step = 0; step <= block; step++) {
			value = feistel(value);
			if (value < (uint64_t)capacity_) {
				return (LHA_type)value;
			}
		}
		PRINT_ERROR("The preconditioning permutation failed to land inside a namespace of "
			<< capacity_ << " within " << block << " steps, which is impossible for a bijection.")
		return 0;
	}

	LHA_type PreconditioningSelector::At(LHA_type index) const
	{
		if (index >= count_) {
			PRINT_ERROR("Preconditioning selection index " << index << " is past the end of a "
				<< count_ << "-unit selection.")
		}
		switch (strategy_) {
		case PreconditioningStrategy::STREAMING:
			/* Ascending logical order from the start of the namespace: a sequential
			 * writer that has filled a prefix. */
			return index;
		case PreconditioningStrategy::RANDOM:
		default:
			return permute(index);
		}
	}
}
