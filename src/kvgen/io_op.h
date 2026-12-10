#ifndef KVGEN_IO_OP_H
#define KVGEN_IO_OP_H

#include "types.h"

namespace kvgen
{
	enum class OpType { READ, WRITE, DEALLOCATE };

	/* What an access MEANS. The storage interface carries none of this, which is exactly
	 * why the generator emits it alongside: without it you cannot say which request an
	 * access served, which cached block it carried, or by when it was needed. */
	enum class OpKind {
		RESTORE_READ,    //loading an offloaded prefix back -- the TTFT-critical path
		PREFILL_WRITE,   //offloading KV computed during prefill
		/* NO PRODUCER. Nothing in src/ or tools/ ever sets this, and no flag can reach
		 * it: decode-time KV growth is unmodelled (output_tokens is carried and unused),
		 * and the traces carry no per-token decode timeline to model it from. It is a
		 * declared schema slot so a consumer can distinguish the two write classes if a
		 * future stage produces them; today every trace emits zero of these. Do not read
		 * its absence as "this workload has no decode writes". */
		DECODE_WRITE,
		EVICT_TRIM,      //returning capacity for a block the host knows is dead
		/* ---- MoE expert weights (2026-09-13) ----
		 *
		 * Appended, never inserted: the sidecar's KV rows must not move. An expert read is
		 * a different thing from a KV restore read and is named so -- it is on the forward
		 * pass's critical path rather than the prefill's, its deadline is the LAYER's start
		 * rather than the request's TTFT, and it can never be a write-after-read because
		 * expert weights are immutable once staged. */
		EXPERT_DEMAND_READ,
		EXPERT_PREFETCH_READ,
		EXPERT_STAGE_WRITE
	};

	/* One storage access, plus the semantics the device never sees.
	 *
	 * The first five fields are all a block device needs and map 1:1 onto MQSim's ASCII
	 * trace columns. Everything after them is the parallel semantic record. */
	struct IoOp
	{
		//---- what the device sees ----
		/* SUBMISSION time: when the caching layer asked for this access, not when a
		 * device started serving it. The gap between the two is queueing inside the
		 * caching software's bounded worker pool, and it is not something the generator
		 * may assert -- it emerges from the consumer's service times against
		 * Config::io_threads. A generator that stamped issue times here would be
		 * inventing the one quantity the rig exists to measure. */
		time_ns_t time{ 0 };
		lba_t lba{ 0 };
		sectors_t sectors{ 0 };
		OpType type{ OpType::WRITE };
		uint16_t device_id{ 0 };

		//---- what it means ----
		uint64_t io_id{ 0 };
		OpKind kind{ OpKind::PREFILL_WRITE };
		uint64_t request_id{ 0 };
		session_id_t session_id{ -1 };
		uint32_t turn{ 0 };
		/* The cached object this access carries: a KV block's prefix-chain id, or, for the
		 * expert kinds above, the (layer, expert) uid. One field because it is the same
		 * question -- which object -- and two would invite reading the wrong one. */
		block_id_t block_id{ 0 };
		uint32_t block_depth{ 0 };     //index in the request's prefix chain
		uint16_t layer{ 0 };           //which layer slice, when storing layer-wise
		uint32_t tokens_in_block{ 0 };
		uint16_t placement_hint{ 0 };  //FDP reclaim unit / ZNS zone the host asked for

		/* ---- MoE only; 0 on every KV op ----
		 *
		 * `step_id` is the forward pass, which is the unit of demand for expert weights
		 * the way the request is for a KV cache. `split_index/count` say which piece of
		 * one expert this command is: an expert is far larger than a device command (132
		 * of them for DeepSeek-V2-Lite at this box's 128 KiB ceiling), and a consumer that
		 * wants per-object latency has to know when the last piece landed. */
		uint64_t step_id{ 0 };
		uint32_t split_index{ 0 };
		uint32_t split_count{ 0 };

		/* Lower issues first when both are runnable. Restore reads block the forward
		 * pass, so they outrank writes that merely need to land eventually -- which is
		 * what LMCache's priority executor does. A consumer honouring io_threads but
		 * ignoring this would report a latency the real stack never produces. */
		uint8_t priority{ 0 };

		/* By when this access was needed, in absolute ns.
		 *
		 * For a restore read that is the request's TTFT budget; under layer-wise storage
		 * each layer has its OWN deadline, one layer-time apart, because layer L's KV is
		 * only needed when layer L runs. Collapsing that to one number per block throws
		 * away the scheduling problem. 0 means no deadline was modelled. */
		time_ns_t deadline{ 0 };
	};

	inline const char* ToString(OpType t)
	{
		switch (t) {
		case OpType::READ: return "READ";
		case OpType::WRITE: return "WRITE";
		default: return "DEALLOCATE";
		}
	}

	inline const char* ToString(OpKind k)
	{
		switch (k) {
		case OpKind::RESTORE_READ: return "RESTORE_READ";
		case OpKind::PREFILL_WRITE: return "PREFILL_WRITE";
		case OpKind::DECODE_WRITE: return "DECODE_WRITE";
		case OpKind::EVICT_TRIM: return "EVICT_TRIM";
		case OpKind::EXPERT_DEMAND_READ: return "EXPERT_DEMAND_READ";
		case OpKind::EXPERT_PREFETCH_READ: return "EXPERT_PREFETCH_READ";
		default: return "EXPERT_STAGE_WRITE";
		}
	}
}

#endif // !KVGEN_IO_OP_H
