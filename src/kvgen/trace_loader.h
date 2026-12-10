#ifndef KVGEN_TRACE_LOADER_H
#define KVGEN_TRACE_LOADER_H

#include <string>
#include <vector>
#include "trace.h"

namespace kvgen
{
	/* Loads a KV-cache trace and expands its arrival times.
	 *
	 * Hand-rolled rather than pulling in a JSON dependency: the schema is fixed and
	 * known, and the files reach 132 MB. */
	class TraceLoader
	{
	public:
		struct Stats
		{
			uint64_t requests{ 0 };
			uint64_t block_refs{ 0 };
			uint64_t distinct_blocks{ 0 };
			uint64_t distinct_timestamps{ 0 };
			uint64_t sessions{ 0 };
			double span_seconds{ 0.0 };
			/* Infinite-cache prefix hit ratio computed from the trace alone: the ceiling
			 * a replay must reproduce when nothing is evicted, and hence the correctness
			 * gate. Reported under both tail conventions, because they differ and the
			 * gate must compare like with like.
			 *
			 * A request's last block is partial whenever input_length is not a multiple
			 * of the block size. LMCache does not store it by default, so it can never be
			 * hit -- and the ceiling is correspondingly lower. (A partial tail can never
			 * collide with a full block: covering a different token count gives it a
			 * different hash.) */
			double predicted_hit_ratio{ 0.0 };          //tails stored
			double predicted_hit_ratio_no_tail{ 0.0 };  //tails not stored (LMCache default)
			/* The same two ceilings under PREFIX-CHAINED identity, where a block reached
			 * by two different prefixes is two blocks. They differ from the content
			 * figures above only when a trace has such blocks -- qwen_traceA does, the
			 * other three validation traces do not. The gate must use whichever identity
			 * the run uses, or it compares the run against a ceiling for a different
			 * cache. */
			double predicted_hit_ratio_chain{ 0.0 };
			double predicted_hit_ratio_chain_no_tail{ 0.0 };
			/* distinct_blocks counts every distinct id IN THE TRACE, tails included. It
			 * is NOT the number of blocks a run stores: with save_unfull_chunk off the
			 * tails are never written. Reading the first as the second is an easy and
			 * expensive mistake -- it manufactured a 4.5-8.8% "distinct-block error" that
			 * did not exist -- so the stored figure is carried separately. */
			uint64_t distinct_blocks_stored{ 0 };
			uint64_t distinct_blocks_chain{ 0 };
			uint64_t distinct_blocks_chain_stored{ 0 };
			bool binned{ false };
			time_ns_t bin_width_ns{ 0 };
		};

		/* Parses `path`, asserts the block-count invariant on EVERY record, then rewrites
		 * arrival times per `model`. Throws std::runtime_error naming the offending line
		 * if a record violates the invariant: a silent mismatch would mean measuring a
		 * workload that is not the one in the file.
		 *
		 * `block_tokens` must match the trace's own granularity -- 512 for Mooncake, 16
		 * for Qwen-Bailian, or the rig chunk size for a retargeted trace.
		 * `time_scale` converts the trace's time unit to seconds: 1e-3 for Mooncake's
		 * milliseconds, 1.0 for Qwen-Bailian's float seconds. */
		static std::vector<TraceRequest> Load(
			const std::string& path, TraceFormat format, uint32_t block_tokens,
			ArrivalModel model, int seed, double time_scale, Stats& stats_out);

		static TraceFormat DetectFormat(const std::string& path);

	private:
		static bool parseLine(const char* begin, const char* end, TraceFormat format,
			TraceRequest& out, double& raw_timestamp);
		static void applyArrivalModel(std::vector<TraceRequest>& reqs,
			const std::vector<double>& raw_ts, ArrivalModel model,
			int seed, double time_scale, Stats& stats);
	};
}

#endif // !KVGEN_TRACE_LOADER_H
