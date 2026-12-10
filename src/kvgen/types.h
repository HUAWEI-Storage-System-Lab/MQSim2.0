#ifndef KVGEN_TYPES_H
#define KVGEN_TYPES_H

/* Scalar types for the KV-cache workload generator.
 *
 * Deliberately self-contained: the generator must not depend on any simulator's
 * headers. It produces a stream of storage accesses in LOGICAL address space; whichever
 * consumer takes them -- a trace file, MQSim, a future fabric model -- converts at its
 * own boundary. That separation is what lets the generator be tested, and used, without
 * a simulator present at all. */

#include <cstdint>

namespace kvgen
{
	using lba_t = uint64_t;       //logical block (sector) address, host-side
	using sectors_t = uint32_t;   //length in sectors
	using time_ns_t = int64_t;    //simulated or wall-clock nanoseconds
	using block_id_t = uint64_t;  //a trace's prefix-block hash id
	using session_id_t = int64_t; //-1 when the trace does not identify sessions

	/* ---- MoE expert weights (2026-09-13) ----
	 *
	 * An expert is named by (layer, expert), and the pair is packed into one 64-bit key
	 * because it is the cache's map key, the placement map's key and the reuse curve's
	 * reference-string symbol, and three separate pair types would be three chances to mix
	 * up the order. A KV block id and an expert uid are NOT interchangeable, which is why
	 * this is its own name rather than a reuse of block_id_t. */
	using step_id_t = uint64_t;
	using layer_id_t = uint32_t;
	using expert_id_t = uint32_t;
	using expert_uid_t = uint64_t;

	inline constexpr expert_uid_t MakeExpertUid(layer_id_t layer, expert_id_t expert)
	{
		return ((expert_uid_t)layer << 32) | (expert_uid_t)expert;
	}
	inline constexpr layer_id_t UidLayer(expert_uid_t u) { return (layer_id_t)(u >> 32); }
	inline constexpr expert_id_t UidExpert(expert_uid_t u) { return (expert_id_t)(u & 0xffffffffull); }

	/* 512 B is the near-universal logical block size, and what MQSim's LHA space uses.
	 * Kept as a named constant so a 4Kn device only needs one change. */
	constexpr uint32_t kSectorBytes = 512;

	/* NVMe encodes transfer length in a 16-bit NLB field, so a single command can carry
	 * at most 65,536 logical blocks. At 512 B that is a 32 MiB ceiling -- which a
	 * 512-token DeepSeek-V3 block (34.31 MiB) exceeds and must be split to respect. */
	constexpr sectors_t kMaxSectorsPerCommand = 65535;

	constexpr uint64_t kMiB = 1024ull * 1024ull;
	constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
	constexpr uint64_t kTiB = 1024ull * 1024ull * 1024ull * 1024ull;
}

#endif // !KVGEN_TYPES_H
