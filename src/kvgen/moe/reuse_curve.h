#ifndef KVGEN_MOE_REUSE_CURVE_H
#define KVGEN_MOE_REUSE_CURVE_H

#include <cstdint>
#include <map>
#include <vector>
#include "kvgen/moe/trace.h"
#include "kvgen/types.h"

namespace kvgen { namespace moe
{
	/* THE EXACT LRU HIT COUNT AT EVERY CAPACITY AT ONCE -- a histogram, not a simulation.
	 *
	 * Mattson's stack-distance analysis (Mattson et al., IBM Systems Journal 9(2), 1970).
	 * For a stack algorithm such as LRU, an access is a hit at capacity C if and only if
	 * the number of DISTINCT objects referenced since that object's previous reference is
	 * strictly less than C. So one pass over the reference string, recording that number
	 * per access, yields the whole miss-ratio curve: hits(C) = sum of the histogram below
	 * C. No cache is simulated and no capacity is chosen in advance.
	 *
	 * WHY THIS WORKLOAD GETS A THEOREM AND THE KV CACHE DID NOT. The method needs a fixed
	 * reference string and uniform object sizes. Expert weights give both: the router's
	 * choices are the trace, and every expert of a model is the same size. A KV cache has
	 * neither -- its population grows with traffic and its chunks are only uniform within
	 * one block size -- which is why the KV side could judge its cache model only against
	 * an LMCache run.
	 *
	 * WHAT IT IS FOR. The engine, under LRU with no prefetch, must reproduce this count as
	 * an INTEGER at any capacity. That makes a cache defect fail `make test` rather than
	 * surface later as a disagreement with a reference -- and it exists before any GPU has
	 * been switched on. It is also the composition identity for tiers: under inclusive
	 * admission, the loads reaching the SSD are exactly the curve's misses at the HOST
	 * capacity, whatever the GPU tier above it does.
	 *
	 * Cost: one pass, O(N log N) in the reference count, and 4 bytes per reference for the
	 * Fenwick tree. */
	class ReuseCurve
	{
	public:
		struct Stats
		{
			uint64_t references{ 0 };
			/* First touches. These miss at EVERY capacity, so they are the floor on loads
			 * and the reason a hit ratio never reaches 1. */
			uint64_t compulsory{ 0 };
			uint64_t max_stack_distance{ 0 };
		};

		/* The reference string the curve is built over: every (layer, expert) demand, in
		 * the order the router produced it. One entry per expert per layer per step -- the
		 * set, not the tokens, because a layer loads an expert once however many tokens
		 * chose it. */
		static std::vector<expert_uid_t> ReferenceString(const std::vector<RoutingStep>& steps);

		/* The reference string of ONE layer, in router order.
		 *
		 * A per-layer expert pool is a different cache from a global one of the same total
		 * size, and it has its own identity: with C slots per layer, the demands that reach
		 * the device are the SUM over layers of that layer's own curve at C. This exists so
		 * that identity can be stated, because the reference system's pool is per layer --
		 * vLLM allocates one w13/w2 pair per MoE layer, so a layer's slots cannot hold
		 * another layer's expert. Modelling it as one global cache would compare two
		 * different policies. */
		static std::vector<expert_uid_t> ReferenceStringForLayer(
			const std::vector<RoutingStep>& steps, layer_id_t layer);

		/* Every layer's curve, keyed by layer. `SumMissesAt(c)` is then the per-layer
		 * composition's gated identity. */
		static std::map<layer_id_t, ReuseCurve> PerLayer(const std::vector<RoutingStep>& steps);
		static uint64_t SumMissesAt(const std::map<layer_id_t, ReuseCurve>& per_layer,
			uint64_t capacity_per_layer);

		void Build(const std::vector<expert_uid_t>& refs);

		/* Exact LRU hits at this capacity, in objects. Capacity 0 gives 0; capacity at or
		 * above the distinct count gives references - compulsory. */
		uint64_t HitsAt(uint64_t capacity) const;
		uint64_t MissesAt(uint64_t capacity) const;
		double HitRatioAt(uint64_t capacity) const;

		/* index = stack distance, value = accesses at that distance. Compulsory misses are
		 * NOT in here -- they have no finite distance -- and are counted separately, which
		 * is why HitsAt is a prefix sum of this and MissesAt is not. */
		const std::vector<uint64_t>& Histogram() const { return hist_; }
		const Stats& GetStats() const { return st_; }

		/* The smallest capacity beyond which nothing improves. */
		uint64_t MaxUsefulCapacity() const { return (uint64_t)hist_.size(); }

	private:
		std::vector<uint64_t> hist_;
		Stats st_;
	};
}}

#endif // !KVGEN_MOE_REUSE_CURVE_H
