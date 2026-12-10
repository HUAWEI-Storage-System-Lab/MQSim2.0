#ifndef KVGEN_MOE_TRACE_LOADER_H
#define KVGEN_MOE_TRACE_LOADER_H

#include <cstddef>
#include <string>
#include <vector>
#include "kvgen/moe/geometry.h"
#include "kvgen/moe/trace.h"

namespace kvgen { namespace moe
{
	/* Loads a routing trace and asserts five invariants on EVERY record.
	 *
	 * Hand-rolled over the JSONL, reusing the KV loader's scanners: the schema is fixed and
	 * the files are large. Every refusal names the line, because a silently-folded bad
	 * record means measuring a workload that is not the one in the file -- and for this
	 * workload the two most likely bad records (per-token and per-request routing) are
	 * wrong by a large FACTOR while remaining entirely plausible at the count level. */
	class MoeTraceLoader
	{
	public:
		struct Stats
		{
			uint64_t steps{ 0 };
			uint64_t layer_demands{ 0 };
			uint64_t expert_refs{ 0 };        //the reuse curve's reference-string length
			uint64_t distinct_experts{ 0 };
			uint64_t prefill_steps{ 0 };
			uint64_t decode_steps{ 0 };
			uint64_t unknown_phase_steps{ 0 };
			/* Per-layer records that were folded into steps. Nonzero means the trace came
			 * from a bare router hook, so the step boundaries are the loader's inference
			 * (see the folding rule) rather than the capture's statement. */
			uint64_t folded_layer_records{ 0 };
			uint64_t records_without_batch{ 0 };
			/* Request metadata records seen. They are not demands and produce no I/O. */
			uint64_t request_records{ 0 };
			uint32_t max_batch_tokens{ 0 };
			double mean_batch_tokens{ 0.0 };
			double mean_experts_per_demand{ 0.0 };
			/* True only when EVERY layer demand carries a time. A partially-timed trace is
			 * not a cadence: mixing captured and modelled layer times inside one run makes
			 * a timing figure that is neither. */
			bool cadence_captured{ false };
			time_ns_t first_arrival{ 0 };
			time_ns_t last_arrival{ 0 };
			double span_seconds{ 0.0 };
		};

		/* `time_scale` converts the trace's OWN time unit to seconds, as on the KV side.
		 *
		 * A record carrying `timestamp_ns` is nanoseconds by definition, and passing a
		 * time_scale other than 1 with such a trace is REFUSED rather than ignored: the
		 * two readings differ by 1e9, and a silently ignored flag is exactly how the KV
		 * side once offered 3,000 requests in 0.663 s and called it paced. */
		static std::vector<RoutingStep> Load(const std::string& path,
			const MoeModelGeometry& geom, double time_scale, Stats& stats_out,
			std::vector<RequestRecord>* requests_out = nullptr);

	private:
		static void finishStep(RoutingStep& s, const MoeModelGeometry& geom,
			size_t line_no, Stats& st);
	};
}}

#endif // !KVGEN_MOE_TRACE_LOADER_H
