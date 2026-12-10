#ifndef KVGEN_MOE_EXPERT_CACHE_H
#define KVGEN_MOE_EXPERT_CACHE_H

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "kvgen/types.h"

namespace kvgen { namespace moe
{
	/* ONE CACHE TIER OVER EXPERTS. Capacity is in OBJECTS, not bytes, because every expert
	 * of a model is the same size -- which is also why the reuse curve is exact and why
	 * this class can be gated against it.
	 *
	 * THE POLICY LADDER. Each rung adds one thing over the rung below, so a difference in
	 * a result can be attributed to a mechanism rather than to "the policy":
	 *
	 *   LRU      recency. THE GATE: with admission at the demand and no prefetch, this
	 *            must reproduce ReuseCurve::HitsAt(capacity) as an integer, at every
	 *            capacity, on every trace. It is a theorem, not a calibration.
	 *   FIFO     admission order only -- recency's negative control. Where LRU and FIFO
	 *            agree, recency is doing no work.
	 *   LFU      frequency instead of recency.
	 *   OPTIMAL  Belady: evict the resident whose next use is furthest away. The CEILING.
	 *            No policy can beat it, which is what makes it the yardstick for a
	 *            prefetcher rather than another arm.
	 *
	 * A policy a deployed system actually uses is added only when it has been read off
	 * that system's source AND verified against its own evictions -- never adopted because
	 * its totals happened to match.
	 *
	 * ADMISSION HAPPENS AT THE DEMAND, in reference order. That is what makes the LRU
	 * identity hold: admitting at fill COMPLETION instead reorders the stack by the
	 * service times, and the resulting hit count is then a property of the device rather
	 * than of the policy. The engine above models a fill in flight separately, so a second
	 * requester joins it instead of issuing another read. */
	enum class CachePolicy { LRU, FIFO, LFU, OPTIMAL };

	const char* ToString(CachePolicy p);
	bool ParseCachePolicy(const std::string& s, CachePolicy& out);

	class ExpertCache
	{
	public:
		struct Stats
		{
			uint64_t references{ 0 };
			uint64_t hits{ 0 };
			uint64_t misses{ 0 };
			uint64_t admissions{ 0 };
			uint64_t evictions{ 0 };
		};

		/* `capacity` is in experts. 0 means the tier is OFF -- every reference misses and
		 * nothing is ever admitted, which is the honest model of "there is no such tier"
		 * and is distinct from a capacity of 1. */
		void Configure(uint64_t capacity, CachePolicy policy);

		/* OPTIMAL needs the future, so it must be given the whole reference string before
		 * the run. Refused for any other policy rather than ignored: a silently unused
		 * argument here would mean an "OPTIMAL" arm that was really LRU. */
		void SetFutureReferences(const std::vector<expert_uid_t>& refs);

		bool Contains(expert_uid_t uid) const { return where_.count(uid) != 0; }
		uint64_t Capacity() const { return capacity_; }
		uint64_t Size() const { return (uint64_t)where_.size(); }
		CachePolicy Policy() const { return policy_; }

		/* One demand. Returns true on a hit. On a miss the object is admitted when
		 * `admit` is set, evicting as many residents as that takes; every victim is
		 * appended to `evicted` (never null-checked away, because a tier composition that
		 * drops victims silently is how an exclusive hierarchy turns into an inclusive one
		 * without anyone noticing). */
		bool Access(expert_uid_t uid, bool admit, std::vector<expert_uid_t>* evicted);

		/* Put an object in without it being a demand -- a prefetch, or a staging preload.
		 * Counts as an admission, not as a reference, so the hit ratio stays a statement
		 * about demands. */
		void Insert(expert_uid_t uid, std::vector<expert_uid_t>* evicted);

		/* Take an object OUT without it being an eviction: an exclusive hierarchy removes
		 * an object from the lower tier when the upper tier promotes it, and that is a
		 * move rather than a capacity decision. Counted separately from evictions for
		 * exactly that reason -- conflating the two would make an exclusive pair's
		 * eviction count meaningless. Returns false if it was not resident. */
		bool Remove(expert_uid_t uid);

		/* Residents, least-valuable first: the order this policy would evict them in. This
		 * is what a `resident.csv` at exit records, and what a FIEMAP of a real cache
		 * directory would be compared against. */
		std::vector<expert_uid_t> ResidentsInEvictionOrder() const;

		void Clear();
		const Stats& GetStats() const { return st_; }

	private:
		/* The victim is always *order_.begin(). `primary` is what the policy ranks by,
		 * ascending; `seq` breaks ties by age so the order is total and reproducible --
		 * two runs of the same trace must evict the same objects in the same order, or
		 * nothing downstream is comparable. */
		struct Key
		{
			uint64_t primary;
			uint64_t seq;
			expert_uid_t uid;
			bool operator<(const Key& o) const
			{
				if (primary != o.primary) return primary < o.primary;
				if (seq != o.seq) return seq < o.seq;
				return uid < o.uid;
			}
		};

		uint64_t rankOf(expert_uid_t uid, uint64_t freq) const;
		void reinsert(expert_uid_t uid, uint64_t freq);

		uint64_t capacity_{ 0 };
		CachePolicy policy_{ CachePolicy::LRU };
		uint64_t seq_{ 0 };
		std::set<Key> order_;
		std::unordered_map<expert_uid_t, Key> where_;
		std::unordered_map<expert_uid_t, uint64_t> freq_;

		/* ---- OPTIMAL only ----
		 *
		 * Every occurrence index per object, so "next use after now" is a binary search
		 * rather than a cursor that has to be kept in step. `ref_index_` is how far
		 * through the string the tier is, and Access() CHECKS the object against it: a
		 * tier that does not see every reference (a second tier consulted only on a miss
		 * above it) cannot run OPTIMAL meaningfully, and that must be an error rather than
		 * a quietly wrong ceiling. */
		std::unordered_map<expert_uid_t, std::vector<uint64_t>> occurrences_;
		std::vector<expert_uid_t> future_;
		bool have_future_{ false };
		uint64_t ref_index_{ 0 };

		uint64_t nextUseAfter(expert_uid_t uid, uint64_t now) const;

		Stats st_;
	};
}}

#endif // !KVGEN_MOE_EXPERT_CACHE_H
