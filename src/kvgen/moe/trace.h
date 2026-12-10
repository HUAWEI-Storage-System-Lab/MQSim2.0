#ifndef KVGEN_MOE_TRACE_H
#define KVGEN_MOE_TRACE_H

#include <string>
#include <vector>
#include "kvgen/types.h"

namespace kvgen { namespace moe
{
	/* THE UNIT OF DEMAND IS THE BATCH STEP -- one forward pass -- and within it, one
	 * record per MoE layer carrying the UNIQUE set of experts that layer's batch chose.
	 *
	 * Not the token, and not the request. A layer loads an expert ONCE however many of the
	 * step's tokens routed to it, so:
	 *
	 *   a per-TOKEN record over-counts a shared load by up to top_k x batch_tokens;
	 *   a per-REQUEST record over-counts it once per request in the batch.
	 *
	 * Both are what a naive router hook emits, and both inflate device traffic by a factor
	 * that nothing downstream would reveal -- the hit ratios stay plausible and only the
	 * byte count is wrong. The loader therefore REFUSES both shapes rather than folding
	 * them silently (trace_loader.h, invariants 1 and 2).
	 *
	 * The schema, one JSON object per line:
	 *
	 *   {"timestamp_ns": 42200000, "step": 1, "phase": "decode", "batch_tokens": 1,
	 *    "request_ids": [17],
	 *    "layers": [{"layer": 1, "experts": [3,7,11,20,44,61], "tokens": [1,1,1,1,1,1]},
	 *               {"layer": 2, "experts": [0,5,9,33,41,58]}]}
	 *
	 * A bare PER-LAYER record -- {"timestamp_ns":..., "layer": 1, "experts": [...]} , which
	 * is what a router hook naturally emits with no step wrapper -- is folded into steps by
	 * the loader, and each record's own timestamp becomes that layer's `layer_time`. */
	enum class RoutingPhase { UNKNOWN, PREFILL, DECODE };

	const char* ToString(RoutingPhase p);

	struct LayerDemand
	{
		layer_id_t layer{ 0 };
		/* The unique set. Order is the trace's; the engine must not depend on it, and
		 * `test_moe_trace` asserts a permuted set produces identical traffic. */
		std::vector<expert_id_t> experts;
		/* Tokens routed to each expert, parallel to `experts`. Empty when the trace does
		 * not carry it -- it is metadata for skew analysis, never a multiplier on the
		 * load: the expert is fetched once whatever this says. */
		std::vector<uint32_t> tokens;
		/* WHEN THIS LAYER RAN, from the capture. -1 when the trace does not say.
		 *
		 * This is the captured cadence, and it is class A: where it exists it replaces a
		 * `--layer-compute-us` guess outright, because the interval between consecutive
		 * layers IS the compute the model did between them. The sentinel is -1 and not 0
		 * because a capture that starts at t = 0 has a legitimate layer time of 0. */
		time_ns_t layer_time{ -1 };
	};

	/* OPTIONAL METADATA, not a demand: the request whose tokens the steps below served.
	 *
	 * A real router capture interleaves these with the routing records, because the hook
	 * that sees the router does not see the scheduler and the two have to be joined later.
	 * They carry no expert demand and produce no I/O; they exist so a per-request figure
	 * (TTFT, tokens served) can be joined to the steps that did the work.
	 *
	 * `arrival` is the SCHEDULE -- when the driving trace asked for the request -- while a
	 * RoutingStep's `arrival` is when the forward pass was OBSERVED to run. The two are
	 * different clocks and the difference between them is queueing, which is a result. Do
	 * not conflate them. */
	struct RequestRecord
	{
		int64_t request_id{ -1 };
		int64_t session_id{ -1 };
		time_ns_t arrival{ 0 };
		uint32_t input_tokens{ 0 };
		uint32_t output_tokens{ 0 };
	};

	struct RoutingStep
	{
		step_id_t step{ 0 };
		time_ns_t arrival{ 0 };
		RoutingPhase phase{ RoutingPhase::UNKNOWN };
		/* 0 means the trace did not say. Invariants that need it are relaxed rather than
		 * guessed, and the loader counts how often that happened so a trace missing it
		 * cannot pass for one that carries it. */
		uint32_t batch_tokens{ 0 };
		std::vector<int64_t> request_ids;
		std::vector<LayerDemand> layers;
	};
}}

#endif // !KVGEN_MOE_TRACE_H
