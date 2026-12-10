#ifndef KVGEN_TRACE_H
#define KVGEN_TRACE_H

#include <string>
#include <vector>
#include "types.h"

namespace kvgen
{
	/* One request read from a KV-cache trace. Two schemas normalise into this record:
	 *
	 *   Mooncake FAST'25   {timestamp(ms), input_length, output_length, hash_ids}
	 *   Qwen-Bailian       {chat_id, parent_chat_id, timestamp(s float), input_length,
	 *                       output_length, type, turn, hash_ids}
	 *
	 * `hash_ids` are documented as prefix block hashes -- the id at index i covering
	 * blocks 0..i, so an identical id would imply an identical prefix. THAT IS NOT TRUE
	 * OF EVERY TRACE. Measured: on qwen_coder, Mooncake conversation and Mooncake
	 * toolagent every id does have exactly one prefix, but on qwen_traceA 5,629 ids
	 * appear under more than one parent, so the id is a per-block content hash there.
	 *
	 * It matters because LMCache does not key by content. Its token database chunks the
	 * token stream and chains each chunk's hash onto the prefix before it, so the same
	 * content reached by two prefixes is two keys and gets stored twice. Counting
	 * distinct prefix paths predicts the reference's distinct written keys EXACTLY on all
	 * four traces (477,749 / 195,475 / 13,120 / 11,235) where counting distinct content
	 * hashes is 2.88% short on qwen_traceA and exact on the other three. So `chain_ids`
	 * below carries the prefix-chained identity and Config::block_identity selects it.
	 *
	 * The loader asserts len(hash_ids) == ceil(input_length / block_tokens), which does
	 * hold in 100% of records in every released trace and is a separate invariant. */
	struct TraceRequest
	{
		time_ns_t arrival{ 0 };
		uint32_t input_tokens{ 0 };
		uint32_t output_tokens{ 0 };
		/* The CONVERSATION this request belongs to, not the request's own id.
		 *
		 * Qwen-Bailian's `chat_id` is unique per request and the conversation is the
		 * chain of `parent_chat_id` links, so the loader resolves each request to its
		 * root. Reading chat_id as a session id would make every prefix hit look
		 * cross-session, which is wrong and not obviously wrong.
		 *
		 * -1 when the trace identifies no sessions at all, as Mooncake does not. */
		session_id_t session_id{ -1 };
		session_id_t request_id{ -1 };   //the trace's own per-request id, if it has one
		session_id_t parent_id{ -1 };
		uint32_t turn{ 0 };
		std::vector<block_id_t> hash_ids;
		/* Prefix-chained identity: chain_ids[d] mixes hash_ids[0..d] in order, so two
		 * requests sharing a prefix share those entries and the same content under a
		 * different prefix does not collide. Filled by the loader for every trace,
		 * whether or not the trace's own ids already happen to be prefix-unique. */
		std::vector<block_id_t> chain_ids;
	};

	/* Mix a block into a prefix chain. Order-dependent by construction, which is the
	 * whole point: chain(a, b) != chain(b, a). splitmix64 finalisation, so a 64-bit
	 * collision needs about 2^32 distinct prefixes before it is likely -- the largest
	 * trace here has 4.8e5. */
	inline block_id_t chainBlock(block_id_t parent, block_id_t id)
	{
		uint64_t x = (uint64_t)parent + 0x9e3779b97f4a7c15ULL;
		x ^= (uint64_t)id + 0x165667b19e3779f9ULL + (x << 6) + (x >> 2);
		x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
		x ^= x >> 27; x *= 0x94d049bb133111ebULL;
		x ^= x >> 31;
		return (block_id_t)x;
	}

	/* Root of every request's chain. A request's prefix starts at token 0, so the chain
	 * restarts here rather than continuing from whatever ran before. */
	constexpr block_id_t kChainRoot = 0x243f6a8885a308d3ULL;

	enum class TraceFormat { AUTO, MOONCAKE, QWEN_BAILIAN };

	/* How to place arrivals inside a trace's timestamp granularity.
	 *
	 * The two Mooncake production traces carry only 1,180 distinct timestamps, 3,000 ms
	 * apart, for 12,031 and 23,608 requests: arrival times are BINNED, not resolved.
	 * Replaying a bin as one instant manufactures a synchronised burst every 3 s that is
	 * an artefact of the trace format, not a property of the workload -- so the intra-bin
	 * process is an explicit, named input rather than a silent default.
	 *
	 * Traces with resolved timestamps (Qwen-Bailian: ~99.7% distinct at 1 ms) should use
	 * AS_RECORDED, which is exact and needs no model at all. */
	enum class ArrivalModel { AS_RECORDED, /* Fires a whole bin at the bin's own timestamp. On an already-binned trace --
  * the only kind that HAS bins -- that is bit-identical to AS_RECORDED:
  * verified, both produce sidecar sha b821d319f782 on conversation 600, while
  * BIN_UNIFORM and BIN_POISSON differ. It is the naive baseline the other two
  * are measured against, not a distinct arrival model, so a run showing no
  * difference from AS_RECORDED is correct rather than a null result. */
 BIN_BURST, BIN_UNIFORM, BIN_POISSON };

	const char* ToString(TraceFormat f);
	const char* ToString(ArrivalModel m);
	bool ParseTraceFormat(const std::string& s, TraceFormat& out);
	bool ParseArrivalModel(const std::string& s, ArrivalModel& out);
}

#endif // !KVGEN_TRACE_H
