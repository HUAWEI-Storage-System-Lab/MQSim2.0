#ifndef KVGEN_WORKLOAD_H
#define KVGEN_WORKLOAD_H

#include <algorithm>
#include <cstddef>
#include <list>
#include <random>
#include <string>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>
#include "allocator.h"
#include "fs_model.h"
#include "gpu_sched.h"
#include "io_op.h"
#include "trace.h"
#include "trace_loader.h"

namespace kvgen
{
	/* Turns a request stream into a stream of storage accesses.
	 *
	 * This is the generator proper. It knows nothing about any simulator: callers pull
	 * requests one at a time and receive the IoOps that request produces. A trace-file
	 * writer and a simulator's I/O flow are both just callers.
	 *
	 * The reuse structure is REPLAYED, not modelled. The released traces are verifiably
	 * clean prefix tries -- len(hash_ids) == ceil(input/block_tokens) in 100% of records,
	 * every id at exactly one depth, every id with a unique parent -- so a block id
	 * determines its whole ancestry and the hit depth is a lookup. There is no
	 * hit-probability parameter to fit. */
	/* What identifies a block: its content, or the prefix that reaches it.
	 *
	 * LMCache chains a chunk's hash onto the prefix before it, so identity is the PATH.
	 * Content addressing is what a content-addressed cache does, and what the trace's own
	 * hash_ids assume. They coincide only while every block has one prefix. */
	enum class BlockIdentity { PREFIX_CHAIN, CONTENT };

	/* Who decides where a chunk lands. NONE: the layout policies in allocator.h over a raw
	 * arena -- the design under study. EXT4: a model of the filesystem the reference runs
	 * on (fs_model.h), so the emitted addresses are what LMCache's local_disk backend
	 * actually produces. The workload is identical either way; only addresses differ. */
	enum class FsModel { NONE, EXT4 };

	/* THE LOGICAL KV-OPERATION STREAM: what the caching layer was asked, before any
	 * address exists. Every device op in IoOp descends from one of these, but the two are
	 * different records: a GET served from host memory produces no IoOp at all, an EVICT
	 * produces a DEALLOCATE only if trims are on, and a PUT the library deduplicates
	 * (PUT_SKIPPED) produces nothing. Tier analyses and a closed-loop adapter consume this
	 * stream; a device simulator consumes the IoOps. Recorded only when
	 * Config::record_kv_events is set, so the hot path is unchanged otherwise. */
	enum class KvTier : uint8_t { NONE, GPU, CPU, DISK };
	enum class KvOp : uint8_t {
		LOOKUP,        //one per request: how deep the contiguous prefix hit went
		GET,           //a resident block loaded for a request; src = the tier that served it
		PUT,           //a block stored; dst = DISK (LMCache puts to every backend)
		PUT_SKIPPED,   //the put path returned early: key already stored or in flight
		EVICT,         //a block dropped from src to make room
		DECODE_PUT     //a PUT produced during decode (save_decode_cache), dst = DISK
	};
	struct KvEvent
	{
		time_ns_t time{ 0 };
		KvOp op{ KvOp::LOOKUP };
		uint64_t request_id{ 0 };
		block_id_t block_id{ 0 };
		uint32_t depth{ 0 };          //position in the request's prefix chain
		uint32_t tokens{ 0 };         //LOOKUP: tokens hit; otherwise tokens in the block
		uint64_t bytes{ 0 };
		KvTier src{ KvTier::NONE };
		KvTier dst{ KvTier::NONE };
	};
	inline const char* ToString(KvTier t)
	{
		switch (t) {
		case KvTier::GPU: return "GPU";
		case KvTier::CPU: return "CPU";
		case KvTier::DISK: return "DISK";
		default: return "NONE";
		}
	}
	inline const char* ToString(KvOp o)
	{
		switch (o) {
		case KvOp::LOOKUP: return "LOOKUP";
		case KvOp::GET: return "GET";
		case KvOp::PUT: return "PUT";
		case KvOp::PUT_SKIPPED: return "PUT_SKIPPED";
		case KvOp::EVICT: return "EVICT";
		default: return "DECODE_PUT";
		}
	}

	class KvWorkload
	{
	public:
		struct Config
		{
			//---- model geometry: determined, not fitted ----
			uint64_t kv_bytes_per_token{ 0 };
			uint32_t block_tokens{ 512 };
			/* >1 stores one object per (block, layer), as LMCache's use_layerwise does.
			 * The same 512-token block becomes either one 24 MiB I/O or 43 of 576 KiB --
			 * 82 vs 3,507 ops/s for identical logical work. The largest single lever on
			 * what the device actually sees, so it is explicit. */
			uint32_t layers_stored{ 1 };
			/* Largest single device command, in 512 B sectors. THIS IS A PROPERTY OF THE
			 * TARGET DEVICE and must be read off it, not guessed: on the Samsung 9100 PRO
			 * here, /sys/block/nvme1n1/queue/max_hw_sectors_kb is 512, so no command
			 * exceeds 512 KiB = 1,024 sectors.
			 *
			 * The old default of 2,048 (1 MiB) was 2x too permissive, and it is invisible
			 * in any chunk-level comparison. At the OUTPUT level -- the op stream a
			 * simulator consumes -- it halves the op count: a 794,624 B chunk is 1,552
			 * sectors and becomes ONE op at 2,048 where the device issues TWO, and a
			 * 25,362,432 B chunk becomes 25 ops where the device issues 49.
			 *
			 * The NVMe NLB field caps this at 65,535 regardless. */
			sectors_t max_sectors_per_io{ 1024 };
			/* Allocation granularity in bytes: a block's footprint rounds UP to this.
			 *
			 * Not the sector size. Measured against the real thing with FIEMAP: xfs gave
			 * every one of 5,405 chunk files exactly 1,552 sectors for a 792,576-byte
			 * chunk, because it allocates in 4 KiB filesystem blocks --
			 * ceil(792576/4096) = 194 blocks = 1,552 sectors. Rounding to 512 B instead
			 * gives 1,548 and understates every block by 4 sectors, so the emitted LBA
			 * stream drifts from the real one by 0.26% per block and compounds.
			 *
			 * Set 512 for a raw-block backend with no filesystem under it. Chunk sizes
			 * that are already 4 KiB-aligned are unaffected: a 512-token DeepSeek-V4
			 * block is 25,362,432 B = exactly 6,192 blocks either way. */
			uint32_t alloc_granularity{ 4096 };
			/* ---- extent fragmentation ----
			 *
			 * A chunk is not necessarily one contiguous extent. Measured with FIEMAP on
			 * 338 live LMCache chunk files of 25,362,432 B each, written O_DIRECT to xfs:
			 *
			 *   81.7% got 1 extent, 14.8% got 2, 3.6% got 3   (1.22 extents per chunk)
			 *
			 * because the filesystem cannot always find 25 MB contiguous. That raises the
			 * operation count the device sees by 22% and makes the sizes irregular --
			 * pieces of 4.39, 8.39, 16.78 and 20.97 MB were observed -- and operation
			 * count and size distribution are exactly what a simulator consumes, so
			 * emitting one operation per chunk is a direct input error rather than a
			 * detail.
			 *
			 * It grows with chunk size: at 774 KiB chunks 0 of 5,405 files fragmented, so
			 * the defaults are 0 and this has to be asked for, with the measured numbers
			 * quoted at the flag. What is modelled is the extent COUNT and that the pieces
			 * sum to the footprint; the piece-size split is uniform on the allocation
			 * grid, which is NOT calibrated against the observed sizes. */
			double frag_two_extents{ 0.0 };    //P(a block lands in exactly 2 extents)
			double frag_three_extents{ 0.0 };  //P(exactly 3)
			int frag_seed{ 7 };

			//---- serving-stack behaviour, mirroring LMCache's switches ----
			/* LMCache defaults this FALSE, so the partial tail block is not stored. It is
			 * superseded anyway the moment generation starts: the first output token
			 * overwrites its padding and changes its hash, which is why 98.2% of tail
			 * blocks in the Mooncake traces are never read back. */
			bool save_unfull_chunk{ false };

			/* What a block IS. LMCache chains each chunk's hash onto the prefix before it, so
			 * the same content reached by two different prefixes is two keys and is stored
			 * twice. CONTENT keys by the trace's own hash_id instead, which is right for a
			 * content-addressed cache and wrong for LMCache.
			 *
			 * The two agree whenever every block has exactly one prefix, which is three of the
			 * four validation traces; on qwen_traceA 5,629 blocks have more than one and
			 * CONTENT is 2.88% short. Distinct prefix paths predict the reference's distinct
			 * written keys exactly on all four. */
			BlockIdentity block_identity{ BlockIdentity::PREFIX_CHAIN };

			/* Fraction of the live set held free before an evicted extent is reused.
			 * Only meaningful with reuse_freed_space. Measured 0.22 on xfs by
			 * analysis/fs_reuse_probe.py; 0 reproduces immediate reuse. */
			double free_hold{ 0.0 };
			/* ---- decode (2026-09-08): the producer for OpKind::DECODE_WRITE ----
			 *
			 * LMCache's connector skips the store whenever a request is in its decode
			 * phase and save_decode_cache is false (vllm_v1_adapter.py, ReqMeta.
			 * from_request_tracker: `tracker.is_decode_phase and not save_decode_cache`),
			 * and that is the DEFAULT. So by default decode produces no storage traffic at
			 * all, and the decode KV reaches the device one turn later, when the next turn
			 * prefills over it as ordinary input blocks. That is what every validated run
			 * so far replays, and false keeps it byte for byte.
			 *
			 * With it true, the connector stores each chunk as the decode fills it: chunk
			 * boundaries are positions of the WHOLE sequence, so the chunk that becomes
			 * complete first is the request's own partial input tail, then one more per
			 * block_tokens output tokens. This engine produces those puts at
			 *     t = dispatch + decode_start_ns + (chunk_end - input_tokens) * tpot_ns
			 * and keys them so the next turn of the same conversation FINDS them: the id
			 * is taken by lookahead from the first later request whose prefix extends this
			 * one (the trace's own claim of what the continuation is), or synthesised when
			 * no continuation exists (written, never read -- as the reference would).
			 * Puts run on the dispatcher like any other put (they evict, unlink, queue).
			 *
			 * tpot_ns and decode_start_ns are timing inputs the traces do not carry: class D
			 * (declared) until analysis/v2_vllm_driver.py measures them on the rig, class C
			 * after. 0 tpot with save_decode_cache true puts every decode chunk at
			 * decode_start, which is a declared upper bound on how early they can land. */
			/* Cap every request's output_tokens at load time. 0 = take the trace's value.
			 *
			 * A PROPERTY OF HOW THE REFERENCE WAS DRIVEN, not of the trace (class A). The
			 * v2 driver sends max_tokens, so a run against it generates that many tokens
			 * however long the trace says the answer was: on the 2026-09-10/11 sweeps it
			 * generated 64 on 144 of 150 coder requests while the trace's output_length
			 * averages 863. Without this the engine holds each concurrency slot for
			 * out_tokens x tpot -- about fourteen times too long on coder -- and slot
			 * occupancy is what decides how much requests overlap, so it distorts every
			 * concurrency result. Measured: it made the width-1 span 1,470.7 s against the
			 * reference's 246.4 s. */
			uint32_t max_output_tokens{ 0 };
			/* Set every request's output_tokens EXACTLY, rather than capping it. 0 = off.
			 *
			 * Also a property of how the reference was driven (class B), and the reason
			 * the cap alone is not enough: a cap can only shorten. The v2 driver sends
			 * max_tokens and the server generates that many unless it emits EOS first --
			 * 64 on 144 of 150 coder requests, 136 of 150 traceA, 142 of 150 sg-gapped --
			 * so on a trace whose own output_length is SHORTER than max_tokens the cap
			 * leaves the trace's value and the run decodes far too little. Measured:
			 * sg-gapped's trace has p50 output_length 47, so capping at 64 gave 5,292
			 * decode steps where the driver actually produced about 9,378, and every
			 * batch-composition quantity downstream was taken over the wrong run.
			 *
			 * Prefer this over max_output_tokens whenever the reference was driven with a
			 * fixed max_tokens; they are mutually exclusive and Configure() refuses both. */
			uint32_t force_output_tokens{ 0 };
			bool save_decode_cache{ false };
			time_ns_t tpot_ns{ 0 };            //time per output token
			time_ns_t decode_start_ns{ 0 };    //first output token after dispatch (TTFT)

			/* ---- request-level concurrency: how many requests are in flight at once ----
			 *
			 * Everything validated before 2026-09-11 ran the reference at CONCURRENCY 1 --
			 * one request served start to finish before the next -- so at most one restore
			 * was ever outstanding and the device never queued. A real serving stack batches
			 * continuously: up to `max_concurrent_requests` requests are resident, a slot
			 * frees the instant one finishes, and the earliest waiting request takes it. That
			 * is what puts several restores on the device at the same time, which is the
			 * regime a storage study actually wants.
			 *
			 * 0 = unbounded, which IS the historical behaviour: every request is dispatched
			 * at its trace arrival and nothing ever waits for a slot. The default, and the
			 * emitted stream is byte-identical to before this field existed.
			 *
			 * A slot is held from admission until the request finishes decoding, so how long
			 * it is held depends on COMPUTE, which this generator does not model. The two
			 * terms below are therefore class D -- declared, not measured -- and the batch
			 * occupancy is only as right as they are. They are reported in the summary for
			 * exactly that reason. Defaults are this rig's concurrency-1 measurements
			 * (analysis/decode_rate_probe.py, and 4,780 tok/s prefill), which are NOT what a
			 * batched GPU does; quote a concurrency sweep as a storage result, never as a
			 * latency one, unless these have been measured under batching. */
			uint32_t max_concurrent_requests{ 0 };

			/* Where the offered load comes from once concurrency is bounded.
			 *
			 * false (default): requests still arrive at their TRACE times and the slot
			 * limit only throttles them. On a sparse trace that limit never binds -- the
			 * ServeGen subset spreads 150 requests over 23,488 s while a request takes
			 * about a second, so at any N above 1 the emitted stream is byte-identical to
			 * unbounded. Measured, not assumed: N=4 and N=16 both reproduced the N=0 trace
			 * exactly.
			 *
			 * true: the trace's timestamps are IGNORED and a request is admitted the
			 * instant a slot frees, so exactly max_concurrent_requests are resident until
			 * the trace runs out. That is how a fixed-concurrency benchmark offers load,
			 * and it is the only way to hold N requests in flight on a trace whose own
			 * arrivals are sparser than its service time. It is a DECLARED policy (class
			 * D), not a property of the workload: the run no longer reproduces the trace's
			 * pacing, so its op TIMES are not comparable to an as-arrived reference, while
			 * its op SET and addresses still are. */
			bool saturate_admission{ false };
			time_ns_t prefill_fixed_ns{ 0 };       //fixed cost of a prefill, whatever its length
			double prefill_tokens_per_s{ 0.0 };    //0 = prefill is instantaneous

			/* ---- the GPU-side scheduler (include/kvgen/gpu_sched.h) ----
			 *
			 * false (default): a slot is held for the scalar term above, and the emitted
			 * stream is byte-identical to before this field existed.
			 *
			 * true: residency is decided by a step-level model of vLLM's scheduler instead
			 * -- decode first, chunked prefill into a 2,048-token budget, one forward pass
			 * per step, admission capped by the GPU KV cache as well as by max_num_seqs.
			 * The request holds its slot until that scheduler retires it. Its lookup, its
			 * restore reads and its stores happen in the passes that schedule it, as vLLM
			 * does them, and the restores are loaded INSIDE the pass -- the pass does not
			 * run until every read has completed and the chunks are copied in, so every
			 * request resident in that pass waits through it. With a closed-loop caller
			 * (CompleteRead) that completion is the device's, so a slow drive lengthens the
			 * step of everything resident, not only the first token of the request that
			 * asked.
			 *
			 * Class D as a switch; every constant inside GpuSchedParams carries its own
			 * class. It requires max_concurrent_requests != 0, which is the batch width. */
			bool gpu_sched{ false };
			GpuSchedParams sched;
			/* Who decides when a restore read has landed.
			 *
			 * false (default): the engine answers from its own stage-6 read model at
			 * admission, so an open-loop caller -- kvgen_emit -- still gets a defined
			 * residency and the gpu_sched arm is runnable without a simulator.
			 *
			 * true: ONLY CompleteRead() answers. A caller that sets this and then fails to
			 * call CompleteRead() will stall rather than silently fall back to the
			 * analytic time, which is the failure worth having: a closed loop that
			 * quietly re-opens itself is indistinguishable from one that works. */
			bool closed_loop_reads{ false };

			/* ---- the GPU tier (vLLM's own prefix cache) above LMCache ----
			 *
			 * vLLM keeps finished requests' KV blocks in GPU memory and reuses a prefix
			 * from there without asking LMCache at all, so the connector's lookup covers
			 * only the tokens vLLM's cache did not have. Modelled as an LRU over blocks of
			 * gpu_tier_bytes, the KV budget vLLM prints at startup ("GPU KV cache size: N
			 * tokens" -- class B, read off the deployment). A block found here produces
			 * NO KV operation and no device I/O; a block written is admitted here AND put
			 * to LMCache, because the connector stores everything it computes. Running
			 * requests' own blocks are not charged against the budget, so absorption is
			 * an upper bound; stated, not hidden. 0 = no GPU tier, the validated model. */
			uint64_t gpu_tier_bytes{ 0 };

			/* Record the logical KV stream (KvEvent) alongside the IoOps. Off by default:
			 * a caller that wants it drains it with TakeKvEvents(). */
			bool record_kv_events{ false };

			/* ---- eviction: a SEPARATE axis from layout ----
			 *
			 * Layout answers "where does a block go"; eviction answers "which block dies
			 * when space runs out". These were conflated: every layout policy evicted by
			 * arena WRAP, i.e. the log cursor overwrites whatever address it reaches --
			 * FIFO by address, with no regard for how hot the victim is.
			 *
			 * A filesystem-backed cache does not behave that way. LMCache's
			 * LocalDiskBackend runs get_cache_policy(config.cache_policy), default LRU,
			 * with update_on_hit and get_evict_candidates. The difference is not academic:
			 * on the V2 request set at LMCache's own 64 GB cap, arena wrap predicts 4.20%
			 * of prompt tokens reused where LMCache measured 7.49% -- a 44% shortfall,
			 * because the cursor overwrites the shared root block that appears in every
			 * request while LRU keeps it.
			 *
			 * So: ARENA_WRAP to study a log-structured device, LRU to reproduce a
			 * filesystem-backed cache like the reference implementation. */
			EvictionPolicy eviction{ EvictionPolicy::ARENA_WRAP };
			/* Whether freed space is REUSED for later writes. Separate from the eviction
			 * policy, which decides only what dies.
			 *
			 * These were coupled -- LRU implied reuse -- and that is wrong for a
			 * filesystem with room to spare. xfs allocates FORWARD: the O_DIRECT
			 * measurement found 0% backward jumps while it was evicting 2,596 of 2,934
			 * chunks, so it deletes files and still does not write into the holes. Reuse
			 * put new writes back at old low addresses and broke the ascending walk even
			 * with an arena far too large to wrap: 85.5% next-slot against the
			 * reference's 96-100%.
			 *
			 * false models a filesystem with free space; true models a capacity-bound
			 * raw device that has nowhere else to go. */
			/* Probability, per allocation, that the free-space search window RELOCATES to
			 * a random point instead of continuing where the last allocation landed. 0 = the
			 * old first-fit behaviour exactly. Only meaningful with reuse_freed_space.
			 *
			 * This is the mechanism the reference has and neither previous arm had: ONE
			 * compact allocation window that periodically moves. See the long note at
			 * BlockAllocator::reloc_p_ for the measurements, and for why this must be read
			 * off the reference capture you are comparing against rather than tuned -- three
			 * repeats of the identical configuration give 0.0053, 0.0079 and 0.0176. */
			double reloc_p{ 0.0 };
			bool reuse_freed_space{ false };
			/* The arena need not be ours alone: free space broken into runs by other
			 * tenants' data, which the allocator must skip over.
			 *
			 * READ THIS BEFORE USING IT TO EXPLAIN A LAYOUT. It does NOT explain the xfs
			 * measurement it was built for, and the numbers say so:
			 *
			 *   free extents on that filesystem average 119 GB block-weighted
			 *     (xfs_spaceman freesp, via analysis/fs_occupancy.py) -- so other
			 *     tenants' fragmentation is negligible, not the ~3 MB this model needs
			 *   93.3% of chunk extents are exactly adjacent in ADDRESS order -- xfs
			 *     packed them densely into 155 clusters, the largest holding 24%
			 *   yet only 73.4% are adjacent in WRITE order
			 *
			 * Dense clusters visited non-monotonically is what that pattern is, and with
			 * four LMCache I/O threads allocating concurrently the cause is write
			 * CONCURRENCY, not fragmentation. Setting occupancy to 0.38 with a ~3 MB mean
			 * run does reproduce 76% write-order sequentiality, but through a mechanism
			 * the filesystem measurement shows is not operating -- a fitted parameter
			 * standing in for an unmodelled one.
			 *
			 * Keep it for an arena that really is fragmented (a shared raw partition, a
			 * device with a hostile neighbour). Do not use it to model this. fraction 0,
			 * the default, restores the exclusive arena. */
			Occupancy occupancy{};

			//---- stage 5: who places a chunk ----
			/* EXT4 reproduces the reference's placement from ext4's own rules with no fitted
			 * parameter (see fs_model.h for the rules, the probes and the numbers). Under it
			 * every raw-arena layout flag below -- layout, partitions, reuse_freed_space,
			 * free_hold, reloc_p, occupancy, write_streams, frag_* -- is inert. The library
			 * default stays NONE so the layout ladder is unchanged; kvgen_emit defaults to
			 * EXT4 because its job is to reproduce the deployed stack. */
			FsModel fs_model{ FsModel::NONE };
			/* Geometry for the EXT4 model. total_blocks 0 means: the arena is the USABLE size
			 * (what df reports), so add back the metadata the model carves out -- the journal
			 * and the flex-group inode tables -- to get the device size groups are laid over. */
			Ext4Params fs_ext4{};

			//---- the design under study ----
			LayoutPolicy layout{ LayoutPolicy::LOG_ARENA };
			uint32_t partitions{ 1 };
			sectors_t sectors_per_zone{ 0 };
			/* How many bytes the cache RETAINS, as distinct from how much address space it
			 * has. 0 means "the whole arena", which is what the generator assumed.
			 *
			 * Those are two different quantities and conflating them was a real modelling
			 * error. LMCache's max_local_disk_size caps what it KEEPS -- it deletes files
			 * to stay under it -- while the filesystem still has the whole volume to write
			 * INTO: 579 GB free in the measured setup. So the reference evicts heavily and
			 * still walks forward into fresh space, never cycling. A single arena serving
			 * both roles must wrap, and wrapping is what broke the address walk:
			 *
			 *   generator, 8 GB arena  (capacity == address space)   85.5% next-slot
			 *   real, 8 GB cap, 579 GB free                         96-100% next-slot
			 *   generator, 64 GB+ arena (never wraps)                 100% next-slot
			 *
			 * Set arena to the device's address space and retention to the cache's cap to
			 * reproduce a filesystem-backed cache. */
			uint64_t retention_bytes{ 0 };

			/* Deallocate blocks idle longer than this. 0 leaves eviction to arena wrap,
			 * which cannot return capacity early. */
			time_ns_t retention_window{ 0 };
			bool trim_on_evict{ true };

			/* ---- stage 4: the host-memory tier ----
			 *
			 * Size of the CPU tier above the device -- LMCache's max_local_cpu_size,
			 * default 5 GB. 0 disables it, which is the pre-stage-4 behaviour where every
			 * access reaches the device.
			 *
			 * It absorbs READS ONLY, and that is not a simplification: LMCache's
			 * StorageManager.put loops over EVERY backend and submits the put
			 * unconditionally (storage_manager.py:412), while get returns on the first
			 * backend that hits. So the tier is write-through, and no amount of host
			 * memory reduces device write volume. Since most block references in these
			 * traces are writes -- the conversation trace's hit ceiling is 36.6% -- device
			 * traffic stays write-bound however large this is. */
			uint64_t cpu_tier_bytes{ 0 };

			/* ---- write visibility ----
			 *
			 * A block is not readable the instant it is submitted. LMCache's
			 * submit_put_task is ASYNCHRONOUS, so a chunk written for request N may not
			 * be readable when request N+1 looks it up, and that miss is real rather than
			 * an artefact -- production puts are async too.
			 *
			 * Measured, qwen-coder at a 4 GB cap: the reference hits 11.18% with async
			 * puts and 13.93% when each request's puts are drained before the next
			 * lookup. The generator, marking a block resident on submission, said 13.32%
			 * -- matching the SYNCHRONOUS reference to within 4.4%, with the whole
			 * remaining error being this window. It also explains the capacity trend:
			 * more churn means more puts in flight means a wider unreadable window, which
			 * is why the error ran from +0.6% at 128 GB to +859% at 8 GB.
			 *
			 * ON_COMPLETION is the default because it is what LMCache does: insert_key runs
			 * after write_file returns, so a chunk is readable when its write has landed, not
			 * when it was asked for. IMMEDIATE reproduces the pre-2026-09-08 behaviour. A
			 * caller that keeps ON_COMPLETION must supply a completion model -- the queue
			 * below, or write_latency, or CompleteWrite() -- or nothing is ever readable. */
			WriteVisibility write_visibility{ WriteVisibility::ON_COMPLETION };
			/* How long a write takes to become readable, for the OPEN-LOOP path where no
			 * consumer reports completions. A measured input rather than a fitted one: V1
			 * puts device service time at 57.46 ms for a 24 MiB chunk and 0.47 ms at
			 * 774 KiB. A closed-loop caller should leave this 0 and call CompleteWrite()
			 * instead, so the window emerges from real service times. */
			/* A supplied constant is the fallback; PREFER the queue below, which derives it.
			 *
			 * Across requests the hit count is insensitive to the window: the median chunk is
			 * read 30-83 s after it was written on the four canonical traces, and the p1 is
			 * 670 ms / 1,191 ms / 5,999 ms / 3,000 ms (coder / traceA / conv / tool), against
			 * a real window of tens of ms. WITHIN a Mooncake bin it is not insensitive at all:
			 * same-bin requests carry the same timestamp, the reuse distance is exactly 0, and
			 * any positive window turns those into misses -- which is what the reference does
			 * too, since its harness dispatches a bin's requests ~1 ms apart against a 14 ms
			 * write. Nine such reuses on conv600, 49 on tool1k, all in bin 0. An earlier note
			 * here quoted a minimum reuse distance of 2,987 ms and concluded visibility could
			 * not matter; that minimum was computed without same-bin pairs and was wrong. */
			time_ns_t write_latency{ 0 };
			/* THE OPEN-LOOP QUEUE: service model for the internal issue simulation.
			 *
			 * Both zero = off, and write_latency above governs as before. Set both, with
			 * write_visibility ON_COMPLETION, and readable_at stops being a supplied constant:
			 * writes go through a simulated FIFO of io_threads servers and become readable when
			 * their service finishes. The visibility window then EMERGES from offered load,
			 * pool width and service time, which is the whole point -- a supplied window is the
			 * queue delay, and the queue delay is produced by the same offered load whose hit
			 * rate is being predicted.
			 *
			 * Service = svc_overhead_ns + bytes / svc_bandwidth_mbps. A two-parameter fit on
			 * the measured box (215 us, 3,657 MB/s) predicts service p50 within 0-5% across a
			 * 32x chunk-size range on four traces. It does NOT predict the p90: toolagent is
			 * 15,167 us against conversation's 8,324 at the SAME chunk size, so the tail is
			 * load-dependent and a scalar under-predicts queue depth exactly in the saturated
			 * regime that matters most. Treat emergent queue delay as a lower bound until this
			 * carries a distribution.
			 *
			 * For kvgen_emit the right source is MQSim's own ssdconfig -- page program/read
			 * latency, channel and chip counts, transfer rate -- because that is STATIC
			 * configuration, known before any simulation. Feeding back MQSim's simulated output
			 * latencies is a fixed point, not a measurement, and must be declared and iterated
			 * if anyone does it. */
			time_ns_t svc_overhead_ns{ 0 };
			double svc_bandwidth_mbps{ 0.0 };

			/* ---- stage 6, the DISPATCHER: what the put path costs the SUBMITTING thread ----
			 *
			 * A cache layer is asked for a request's chunks one at a time, and each ask costs
			 * the asking thread something before the next can be made. That is why the
			 * reference's per-put submit gap differed on every trace -- 56 / 62 / 47 / 40 us
			 * while the cache fills, 276 / 301 / 2,523 / 2,252 us once every put evicts (coder
			 * / traceA / conv / tool, 2026-09-08 campaign) -- and why a single --submit-gap-us
			 * per trace could only ever be a calibration. Three costs, two of them measured by
			 * an instrument that never sees the comparison:
			 *
			 *   dispatch_put_ns      fixed per-put cost of the caller's loop, ~50 us on the
			 *                        harness (allocate + submit bookkeeping). A property of the
			 *                        CALLER, declared as such; the reference's own value.
			 *   unlink_*             LMCache evicts SYNCHRONOUSLY in submit_put_task: under
			 *                        disk_lock it os.remove()s the victim's file before the new
			 *                        put is queued (local_disk_backend.py, the eviction loop ->
			 *                        batched_remove -> remove). That unlink runs on the caller's
			 *                        thread and scales with the file being freed. Measured by
			 *                        analysis/fs_unlink_probe.py under churn on the arena, three
			 *                        repeats: 103 us at 776 KiB, 1,999 us at 25 MB, i.e. 42.5 us
			 *                        + bytes / 13,008 MB/s. Same shape as the service model, so
			 *                        ONE setting serves every chunk size and emit_matched.sh's
			 *                        guard holds.
			 *
			 *                        HOW MUCH OF THE SUBMIT COST THIS IS. Timed from inside the
			 *                        harness loop (LOOP_PROF), submit_put_task itself costs p50
			 *                        2,336 us on conv and 220 us on coder, against 19.4 and 13.9
			 *                        us for the allocate -- so the size-dependent cost is all in
			 *                        the one call that unlinks, and an allocate that barely moves
			 *                        across a 32x size change rules out a per-byte copy. But the
			 *                        unlink is 79% of conv's p50 and only 34% of coder's; with
			 *                        dispatch_put_ns it reaches 0.87x and 0.70x of the measured
			 *                        gap. The remainder is NOT modelled and NOT explained. It is
			 *                        neither fixed nor proportional (294 us on conv, 67 us on
			 *                        coder), so the O(in-flight) put_tasks scan named here
			 *                        earlier is a guess, not a finding; disk_lock contention with
			 *                        the four executor threads is another. Do not quote either
			 *                        as measured.
			 *   dispatch_request_ns  fixed cost per request before its lookup (the harness's
			 *                        token generation and hashing, 0.6-1 ms cold). Class D,
			 *                        declared, default 0.
			 *
			 * The dispatcher clock is per engine. Request r is looked up at max(arrival, when
			 * the previous request's dispatch finished) + request cost; each restore read
			 * advances it by its blocking read time (the service model, when on -- the
			 * reference's get_blocking is synchronous on the TTFT path); each put by the
			 * unlink cost of whatever it evicted plus the put cost. Same-bin requests
			 * therefore serialise, which is what the reference does and what decides the
			 * first-bin race on the Mooncake traces: whether request 8 finds the root landed
			 * depends on how long requests 1..7 took to dispatch.
			 *
			 * All zero = off: every op of a request carries one timestamp, as before, and the
			 * output is byte-identical to the pre-dispatcher engine (checked by sha256 on all
			 * four canonical traces when this was added). */
			time_ns_t dispatch_request_ns{ 0 };
			time_ns_t dispatch_put_ns{ 0 };
			time_ns_t unlink_overhead_ns{ 0 };
			double unlink_bandwidth_mbps{ 0.0 };
			/* What a blocking restore read costs the dispatcher. NOT the write model: the
			 * reference's get_blocking reads a chunk written seconds earlier straight out of
			 * the page cache, and its measured read service is 36-48 us at 776 KiB and
			 * 1.3-1.4 ms at 25 MB -- ~0 + bytes / 18,566 MB/s, five times faster than its
			 * write_file. Charging reads the write model (as the first version of the
			 * dispatcher did) put the generator's read gaps 5-7x too wide on the hit-heavy
			 * traces. Both zero = reads cost the dispatcher nothing. */
			time_ns_t read_svc_overhead_ns{ 0 };
			double read_svc_bandwidth_mbps{ 0.0 };

			//---- stage 6: the issue model ----
			/* Total layers in the FORWARD PASS, which is not layers_stored: storing
			 * whole-block (layers_stored == 1) does not make the model one layer deep.
			 * 0 falls back to layers_stored. */
			uint32_t model_layers{ 0 };
			/* Concurrency the caching layer allows its storage workers -- the width of the
			 * stage 6 issue queue (exec_free_). It IS read: it sets the emergent queue delay
			 * and therefore the visibility window.
			 *
			 * 4 is LMCache's LocalDiskWorker default (`_DEFAULT_THREAD_COUNT = 4`, config key
			 * disk_io_threads): four worker coroutines pull from the priority queue, so at most
			 * four writes are ever inside write_file at once. Measured on every reference run
			 * of 2026-09-08: peak in-flight is exactly 4 in every 20 s window, on all four
			 * traces.
			 *
			 * This was 32, and the 32 was a misreading. The harness logs show 32 distinct
			 * thread NAMES (asyncio_0..31) because AsyncPQThreadPoolExecutor runs each job via
			 * asyncio.to_thread, which borrows a thread from the event loop's default
			 * ThreadPoolExecutor -- min(32, cpu+4) threads on a 128-core box, named with
			 * asyncio's 'asyncio' prefix. Thread names are not the concurrency bound; the four
			 * workers are. */
			uint32_t io_threads{ 4 };
			/* STAGE 6, THE ISSUE MODEL -- the design, and the record of where it went wrong.
			 *
			 * LMCache's put path is asynchronous and a chunk is readable only once write_file
			 * has RETURNED and insert_key has run. So visibility is ON_COMPLETION, a binary
			 * property of the library, not a tunable window -- and since 2026-09-08 it is the
			 * default here. (An earlier note "measured on four traces, 93,268 hits, zero
			 * exceptions: every hit's write had completed" is a tautology -- a reference hit
			 * is by definition a key in dict, and dict is populated after write_file -- and
			 * proved nothing. The test that mattered was the converse, below.)
			 *
			 * The queue that window comes out of is deep. Submit->issue delay against
			 * issue->done service time, both p50:
			 *
			 *   coder    178 ms queue /  0.43 ms service   =  414x
			 *   conv    17.7 s  queue /  7.13 ms service   = 2483x
			 *   tool    14.2 s  queue /  7.15 ms service   = 1986x
			 *
			 * WHERE THE MOONCAKE OVER-HIT ACTUALLY COMES FROM (2026-09-08, diffed per request
			 * against the reference's req_hits.csv and event log). Every divergent request is
			 * in the FIRST 3 s bin, every divergent chunk is depth 0 -- the shared root -- and
			 * in every case the reference's write of that block was still in flight when the
			 * next same-bin request looked it up: request 0 submits the root, the harness
			 * dispatches requests 1..7 about 1 ms apart, and the 25 MB write lands 14 ms after
			 * submit. They miss, re-put, and LMCache dedups the re-put. The reference's dedup
			 * count equals the generator's excess hits on both traces and both campaigns
			 * (7/7 and 46/46 at 28 GiB, 6/6 and 46/46 at 32 GiB). ON_COMPLETION under the
			 * AS_RECORDED bin timestamps reproduces it -- conv 630 against 632, tool 5,518
			 * against 5,521, coder and traceA byte-identical -- and the last 2 and 3 hits are
			 * requests 8-9 and 10-12, which the harness reached after the root had landed.
			 * That remainder is the dispatcher (Config::dispatch_put_ns), and it moves by one
			 * hit between two reference runs of the same trace. The "minimum reuse distance
			 * 2,987 ms" that once ruled visibility out was computed without same-bin pairs;
			 * in the trace it is 0, nine times on conv600 and 49 on tool1k, all in bin 0.
			 *
			 * WHAT MAY BE AN INPUT AND WHAT MUST EMERGE. Feeding in the visibility WINDOW is
			 * circular -- the window is the queue delay, and the queue delay is produced by the
			 * same offered load whose hit rate is being predicted. Feeding in the STRUCTURE is
			 * not: pool width is a property of LMCache (4, LocalDiskWorker's default; the 32
			 * asyncio_N thread names are the event loop's to_thread pool, not the bound),
			 * invariant across workloads and devices, exactly as legitimate an input as
			 * eviction policy. So:
			 *
			 *   input, class B (LMCache)   io_threads 4; visibility ON_COMPLETION; discipline
			 *                              FIFO. All three measured, no free parameter. The
			 *                              discipline was the open one and the answer is the
			 *                              simplest available: rho(submit order, issue order) is
			 *                              +1.0000 on all four traces with a maximum rank
			 *                              displacement of 3 positions, so the 4 workers pick
			 *                              up strictly in submit order. io_op.h calls it a
			 *                              priority executor; it does not reorder in practice
			 *                              for these workloads.
			 *   input, class C (device)    per-op overhead and bandwidth. On this box a
			 *                              two-parameter fit -- 215 us + size/3,657 MB/s --
			 *                              predicts service p50 within 0-5% over a 32x size
			 *                              range and four traces. The p90 does NOT fit: tool
			 *                              is 15,167 us against conv's 8,324 at the SAME chunk
			 *                              size, so the tail is load-dependent and the model
			 *                              needs a distribution, not a scalar.
			 *   emergent, to validate      queue-delay percentiles; achieved in-flight (~3 on
			 *                              coder against a pool of 4, peak exactly 4); the
			 *                              Mooncake over-hit; and SATURATION, which
			 *                              is independently observable as the 27.0% and 21.2%
			 *                              abandoned puts on conv and tool. That last one has
			 *                              nothing to do with hit rate, which is what makes it
			 *                              worth having.
			 *
			 * WHERE THE DEVICE NUMBERS COME FROM, and the trap. kvgen_replay drives a real
			 * device, so service time is observed and the model closes. kvgen_emit writes a
			 * static trace for MQSim and cannot observe anything, so it must be given the
			 * device model -- and the right source is MQSim's own ssdconfig: page program and
			 * read latency, channel and chip counts, transfer rate, queue depth. Those are
			 * STATIC CONFIGURATION, known before any simulation, so using them is sound.
			 *
			 * Using MQSim's simulated OUTPUT latencies instead is a fixed point, not a
			 * measurement: the trace would depend on latencies that depend on the trace. That
			 * is a legitimate thing to do only if it is declared and iterated to convergence.
			 * It is the same circularity as feeding in the window, one level out, and it will
			 * look like a measurement if nobody says otherwise.
			 *
			 * Note the visibility decision cannot be deferred to the consumer: MQSim's ASCII
			 * format expresses no dependency between a read and the write it waits on (it has
			 * no TRIM code either). Which chunks are hits has to be resolved inside kvgen_emit
			 * at generation time, which is precisely what this model would do. */
			/* WHY THERE IS NO "SCRAMBLE THE WRITE ORDER" KNOB, so nobody adds one again.
			 *
			 * I built two and deleted both. The premise was that LMCache hands a request's
			 * write set to a pool whose jobs land on 32 differently named threads (mean consecutive writes per thread
			 * 1.00), so chunks reach the filesystem in a permuted order, and a later restore
			 * walking the prefix in DEPTH order pays for it. The premise is true. The
			 * conclusion does not follow, for two separate reasons.
			 *
			 * 1. THE GAP IT WAS FIXING WAS AN ANALYSIS BUG. write_lbas.csv records a chunk's
			 *    FILE SIZE -- 16 tokens x 49,536 B = 792,576 B = 1,548 sectors -- while ext4
			 *    allocates the next chunk 1,552 sectors on, because the footprint rounds up to
			 *    the 4 KiB block. Dividing bytes by 512 therefore left a phantom 2 KiB hole
			 *    after EVERY chunk, so no adjacent pair ever coalesced and a prefix that is
			 *    one contiguous 618-chunk run was reported as 618 separate extents. Round the
			 *    reference up to its allocation grain, as this file already does for the
			 *    generator, and the reference is 13-21 extents per restore at p90, not 618.
			 *    analysis/placement_bias.py now takes --alloc-granularity for this.
			 *
			 * 2. PERMUTATION CANNOT MOVE THE METRIC ANYWAY. Reordering which chunk gets which
			 *    slot does not change the SET of slots the restore occupies, and coalesced
			 *    extents depend only on that set. Measured across window widths 1,2,3,4,6,8,16:
			 *    extents per restore stayed at 3-7 at p90 and the write stream stayed 100%
			 *    contiguous, against the reference's 62.5%. What separates the two is HOLE
			 *    STRUCTURE -- other sessions' chunks landing between the chunks of one prefix --
			 *    and that is what --write-streams and --reuse-freed produce.
			 *
			 * WHAT THE HONEST PARAMETERISATION GIVES, and it does not match. Every value
			 * read off LMCache -- --reuse-freed (it unlinks evicted chunk files, so the
			 * filesystem recycles the space), --write-streams 32 (32 distinct writer threads
			 * on write issues), --stream-burst 1 (mean consecutive writes by one thread 1.00,
			 * 99.6% single-write runs), --free-hold 0 (an unlinked file's space is free at
			 * once) -- lands at 7 extents per restore at p50 and 82 at p90, against the
			 * reference's 2-3 and 13-21 over three captures. A single append cursor gives 2
			 * and 3. So the reference sits BETWEEN a single cursor and LMCache's own measured
			 * pool, and neither reaches it. That gap is open; see figures/NOTE.md.
			 *
			 * A set of layout flags that DOES land in the band exists -- ws 8, burst 3,
			 * free-hold 1.2 -- and is deliberately not recorded as a result, because three of
			 * those numbers were swept against the comparison output and two contradict the
			 * measurement above -- tuning parameters until they match a predicted result,
			 * with --free-hold as its worked example here. Do not close this gap by tuning.
			 *
			 * --reuse-freed is separately load-bearing, and not for placement: at the arena's
			 * true size it is what makes the WORKLOAD match. Against the clean reference it is
			 * exact on all four counts -- 70,602 chunks read, 131,677 written, 43,240
			 * resident, 88,437 evicted, 0 wraps. Without it the arena wraps once and every
			 * figure drifts. */
			/* Concurrent allocation streams, each with its own append cursor. 1 = a
			 * single cursor, which is what the generator did.
			 *
			 * THIS DOES NOT REPRODUCE THE xfs MEASUREMENT EITHER, and the thread log says
			 * why. I claimed 4 streams at burst 5 matched it; then measured the run:
			 *
			 *   32 differently NAMED threads served the writes (asyncio_0..31 -- asyncio's
			 *     to_thread pool; the executor itself is 4 wide, see io_threads above)
			 *   the mean run of consecutive writes by ONE thread is 1.10, not 5 --
			 *     91% of runs are a single write
			 *
			 * 32 streams at burst 1 gives ~0% adjacency, against 73.4% measured, so the
			 * threads cannot each be appending into their own region. They allocate from
			 * shared free space and the filesystem places the data.
			 *
			 * What the layout actually is: 155 dense clusters, each internally sequential,
			 * visited in an order unrelated to their addresses -- the rank displacement
			 * between submission order and address order has p50 2,701 of 5,405, i.e.
			 * essentially uncorrelated, while local adjacency stays at 73.4%. That is an
			 * allocator moving between runs of free space, and the runs are ~4 chunks
			 * because EVICTION left chunk-sized holes; the filesystem's own free extents
			 * average 119 GB, so the fragmentation is self-inflicted, not exogenous.
			 *
			 * So the generator should PRODUCE this from its own eviction rather than take
			 * it as a parameter, and its address-ordered free list currently does not: it
			 * coalesces into one ascending sweep and yields 98.7%.
			 *
			 * PARTIALLY UN-RETRACTED. The retraction above concerns WRITE adjacency and
			 * stands there. But concurrency explains about half the READ locality gap,
			 * which matters more since restore reads block inference. Seeks per restore,
			 * qwen-coder at 3,000 requests:
			 *
			 *   real                p50 14   p90 792   single-seek  0%
			 *   1 stream            p50  2   p90   4   single-seek 20%
			 *   32 streams          p50  7   p90  94   single-seek  0%
			 *
			 * Concurrent writers interleave one request's chunks with other requests', so
			 * a later restore gathers them from between. 32 streams (believed at the time
			 * to be LMCache's pool width; it is 4) matches the
			 * single-seek share exactly and halves the p50 gap -- but p50 stays 2x short
			 * and p90 8x short, and the median saturates between 8 and 32 streams while
			 * only the tail grows.
			 *
			 * The retraction was also argued from a 338-write run; at 477k writes the
			 * reference's own write adjacency is 0.084%, so that regime does not hold at
			 * scale. Part of the residual may be measurement rather than model: real
			 * restores are grouped from the read event stream by a time-gap heuristic
			 * (read events carry no request id), which gave 1,553 groups against the
			 * generator's 2,096, and merging inflates seek counts. Put a request id on
			 * the read event before modelling further. */
			uint32_t write_streams{ 1 };
			/* Consecutive writes one stream takes before the next gets a turn.
			 *
			 * Switching on EVERY write is as wrong as never switching: strict round-robin
			 * over 4 streams makes no two consecutive writes adjacent (0% sequential),
			 * where a single cursor gives 98.7% and the real filesystem 73.4%. A worker
			 * handles a run of chunks -- and allocation happens at writeback, which
			 * batches -- so adjacency comes in runs. Sequentiality is about (B-1)/B, so
			 * the measured 73.4% implies B of roughly 4. */
			uint32_t write_stream_burst{ 1 };

			//---- timing, for deadlines and for write submission ----
			time_ns_t ttft_budget{ 0 };      //0 disables deadline computation
			/* Per-layer forward-pass time. Sets both the staggering of per-layer restore
			 * deadlines and WHEN prefill writes become submittable. 0 collapses all
			 * submissions to the request's arrival, which is the pre-stage-6 behaviour
			 * and understates how much of the write burst overlaps compute. */
			time_ns_t layer_compute_time{ 0 };
		};

		struct Stats
		{
			uint64_t requests_replayed{ 0 };
			uint64_t block_refs{ 0 };
			uint64_t block_hits{ 0 };
			uint64_t block_writes{ 0 };
			/* Chunk-level device READS: prefix hits that actually reached storage. Equal to
			 * block_hits with no memory tier configured, and NOT equal once --gpu-tier-tokens
			 * or a CPU tier absorbs some -- the emitter printed block_hits as "chunks read"
			 * until 2026-09-09, which read as device traffic in a GPU-tier sweep and was not. */
			uint64_t block_reads_from_device{ 0 };
			uint64_t rewrites_skipped{ 0 };     //resident but behind an evicted ancestor
			uint64_t tail_blocks_written{ 0 };
			uint64_t tail_blocks_skipped{ 0 };
			/* Hit locality, but only meaningful when the trace identifies sessions.
			 * Mooncake does not, so its hits land in `unattributed_hits` rather than
			 * being silently reported as 100% cross-session. */
			uint64_t same_session_hits{ 0 };
			uint64_t cross_session_hits{ 0 };
			uint64_t unattributed_hits{ 0 };
			uint64_t blocks_evicted{ 0 };
			uint64_t blocks_evicted_unread{ 0 };//written and never read: pure waste
			uint64_t trims_issued{ 0 };
			/* Stage 4. cpu_tier_hits are prefix hits served from host memory, so they
			 * produce NO device read -- that absorption is the whole point of the tier.
			 * Measured against real LMCache: 34.5% of accesses at 24 MiB chunks and 24.6%
			 * at 774 KiB. Note the direction, which a capacity-only model gets wrong: 32x
			 * more chunks resident absorbed LESS, because reuse depth matters more than
			 * resident count. */
			uint64_t cpu_tier_hits{ 0 };
			uint64_t cpu_tier_misses{ 0 };
			uint64_t cpu_tier_evictions{ 0 };
			uint64_t cpu_tier_bytes_resident{ 0 };
			uint64_t gpu_tier_hits{ 0 };        //prefix blocks served by vLLM's own cache
			uint64_t gpu_tier_misses{ 0 };      //prefix blocks that had to ask LMCache
			uint64_t gpu_tier_evictions{ 0 };
			uint64_t decode_blocks_written{ 0 };//DECODE_WRITE puts produced
			uint64_t decode_blocks_looked_ahead{ 0 };  //keyed from a later turn in the trace
			uint64_t decode_blocks_synthesised{ 0 };   //no continuation in the trace
			uint64_t decode_blocks_read_back{ 0 };     //decode puts later hit by a lookup
			double CpuAbsorptionRatio() const
			{
				const uint64_t n = cpu_tier_hits + cpu_tier_misses;
				return n ? (double)cpu_tier_hits / (double)n : 0.0;
			}
			uint64_t read_ops{ 0 };
			uint64_t write_ops{ 0 };
			uint64_t read_bytes{ 0 };
			uint64_t write_bytes{ 0 };
			bool HasSessionAttribution() const
			{
				return (same_session_hits + cross_session_hits) > 0;
			}
			double CrossSessionFraction() const
			{
				const uint64_t n = same_session_hits + cross_session_hits;
				return n ? (double)cross_session_hits / (double)n : 0.0;
			}
			double AchievedHitRatio() const
			{
				return block_refs ? (double)block_hits / (double)block_refs : 0.0;
			}

			/* Reuse weighted by TOKENS rather than by block references.
			 *
			 * These differ, and the difference is not small: a request whose prefix hits
			 * for 3 of 20 blocks contributes 3/20 to the block-weighted ratio, but its
			 * 3 blocks of tokens against a possibly-partial 20th block to this one.
			 * Block-weighted is the right measure for device OPERATIONS; token-weighted is
			 * the right measure for PREFILL COMPUTE AVOIDED, and so it is the one a real
			 * serving stack reports -- LMCache counts hit *tokens*. Quote this when
			 * comparing against V2, and AchievedHitRatio when comparing I/O counts. */
			uint64_t hit_tokens{ 0 };
			uint64_t input_tokens{ 0 };
			double TokenWeightedHitRatio() const
			{
				return input_tokens ? (double)hit_tokens / (double)input_tokens : 0.0;
			}
		};

		void Configure(const Config& cfg, lba_t arena_start, lba_t arena_end);

		/* Report that a block's write has landed, so it becomes readable.
		 *
		 * The honest path for a closed-loop consumer: the unreadable window is then the
		 * real queue delay plus the real service time, with nothing estimated. Mirrors
		 * how the submission side leaves queueing to the caller rather than asserting a
		 * constant. Ignored under WriteVisibility::IMMEDIATE. */
		void CompleteWrite(block_id_t id, time_ns_t when);

		/* A5.3 KVGEN-01, the exact path.  Reports ONE host write, named by the io_id the
		 * engine stamped on the op, so the engine can tell which block and which write
		 * generation it belonged to.  The block becomes readable only when every write of
		 * its current generation has completed SUCCESSFULLY, at the latest of their
		 * completion times.
		 *
		 *   out of order  the latest completion wins, not the earliest
		 *   duplicate     the io_id is consumed on first report; a second is counted missed
		 *   stale         a completion naming an older generation is counted and ignored
		 *   failed        success=false leaves the block unreadable for good
		 *
		 * This counts HOST WRITES -- the operations this engine emitted -- not NVMe child
		 * commands.  When A5.1 splitting lands, one logical host request will produce one
		 * completion and this contract is unchanged.
		 *
		 * MQSim's device model reports no failures today (the CQE's SF_P carries only a
		 * phase tag), so the simulator always passes success=true; the parameter exists so
		 * a transport that CAN fail is not silently treated as succeeding. */
		void CompleteHostWrite(uint64_t io_id, time_ns_t when, bool success = true);
		//A completion naming a write generation the block has already replaced.
		uint64_t CompleteWriteStale() const { return complete_write_stale_; }
		//Writes the caller reported as failed; their block never becomes readable.
		uint64_t CompleteWriteFailed() const { return complete_write_failed_; }
		//Blocks still owing at least one write completion.
		uint64_t WritesOutstandingBlocks() const;

		/* Did CompleteWrite() actually reach a block? A closed-loop caller that reports a
		 * completion for a block the engine has already evicted, or under a key the engine
		 * never had, silently leaves readable_at at INT64_MAX -- the block is then never
		 * readable and reuse collapses with no error anywhere. These two counters make that
		 * failure visible instead of looking like a slow device. */
		uint64_t CompleteWriteApplied() const { return complete_write_applied_; }
		uint64_t CompleteWriteMissed() const { return complete_write_missed_; }
		//Blocks whose readable_at went from INT64_MAX to finite: DISTINCT blocks completed.
		uint64_t CompleteWriteFirst() const { return complete_write_first_; }
		/* Why a prefix walk stopped: the block was not on the device at all, or it was
		 * resident but its write had not landed yet. Under a closed loop those are two
		 * completely different findings -- eviction versus the device being too slow --
		 * and they are indistinguishable in the hit count alone. */
		uint64_t MissAbsent() const { return miss_absent_; }
		uint64_t MissUnreadable() const { return miss_unreadable_; }
		/* How far short the walk fell: readable_at minus the lookup time, at the block that
		 * stopped it. A few microseconds means the device is merely a little behind; a
		 * value near INT64_MAX means the block was never completed at all, which is a
		 * caller bug and not a device property. */
		time_ns_t MissDeficitMax() const { return miss_deficit_max_; }
		uint64_t MissDeficitNever() const { return miss_deficit_never_; }

		/* Loads the trace. Throws std::runtime_error if the block-count invariant fails,
		 * which almost always means block_tokens does not match this trace. */
		void LoadTrace(const std::string& path, TraceFormat format, ArrivalModel model,
			int seed, double time_scale);

		/* Rewinds to the first request and clears all residency and statistics, keeping
		 * the parsed trace. The engine is deterministic, so a run after Reset() is
		 * identical to the first -- which is what lets a caller take a dry pass to gather
		 * workload statistics and then replay the same stream for real. */
		void Reset();

		/* The caller's --limit: no request past the first `n` is sent (0 = whole trace);
		 * requests already sent still finish. For callers that keep stepping to drain. */
		void SetRequestLimit(uint64_t n) { request_limit_ = n; }
		bool Exhausted() const
		{
			return next_request_ >= requests_.size()
				|| (request_limit_ != 0 && next_request_ >= request_limit_);
		}
		size_t RequestsRemaining() const
		{
			const size_t end = (request_limit_ != 0 && request_limit_ < requests_.size())
				? (size_t)request_limit_ : requests_.size();
			return end > next_request_ ? end - next_request_ : 0;
		}

		/* Arrival time of the next request, for a caller that schedules on a clock. */
		time_ns_t NextArrival() const
		{
			return Exhausted() ? 0 : requests_[next_request_].arrival;
		}

		/* Advances one request, appending its accesses to `ops_out` (which is NOT
		 * cleared). `now` is the caller's clock: with a simulator this is simulated time,
		 * which is how storage delay feeds back into arrival timing. Returns false when
		 * the trace is exhausted. */
		bool NextRequest(time_ns_t now, std::vector<IoOp>& ops_out);

		/* Event-driven stepping, for a caller that wants decode puts at THEIR time rather
		 * than batched into the next request. NextEventTime() is the earlier of the next
		 * arrival and the next pending decode put; NextEvent() processes exactly one of
		 * them. With save_decode_cache false this is NextRequest(NextArrival()) exactly. */
		time_ns_t NextEventTime() const;
		/* Is there anything the engine can do by itself? False means: wait for the caller
		 * (CompleteRead / CompleteWrite), or done. NextEventTime() returns 0 for that AND
		 * for an event at t=0, which a flow once could not tell apart. */
		bool HasPendingEvent() const;
		bool NextEvent(std::vector<IoOp>& ops_out);
		bool HasPendingDecode() const { return !decode_pending_.empty(); }

		/* ---- the closed loop ----
		 *
		 * Report that a restore READ has landed. Mirrors CompleteWrite(): the submission
		 * side leaves queueing to the caller, so the completion side must too. A request's
		 * prefill cannot start until every restore read it issued has completed, so under
		 * max_concurrent_requests this is what holds a slot open -- a slow device keeps
		 * requests resident, which keeps the next one waiting. That feedback is the whole
		 * point of running the engine inside the simulator.
		 *
		 * Ignored when max_concurrent_requests is 0: without admission control nothing
		 * waits, and the emitted stream must stay byte-identical to the open-loop path. */
		/* A5.3 KVGEN-11.  `success` is explicit: a restore that did not deliver its data
		 * cannot be treated as one that did.  MQSim's device reports no failures today, so
		 * the simulator passes true; a failed read is counted and releases the request's
		 * slot rather than deadlocking the run, and is visible in CompleteReadFailed(). */
		void CompleteRead(uint64_t io_id, time_ns_t when, bool success = true);
		//Read completions naming no live request: a duplicate, or one reported after finish.
		uint64_t CompleteReadMissed() const { return complete_read_missed_; }
		uint64_t CompleteReadFailed() const { return complete_read_failed_; }
		//Requests holding a slot with at least one restore read still outstanding.
		uint32_t RequestsAwaitingReads() const
		{
			uint32_t n = 0;
			for (const auto& kv : in_flight_) if (kv.second.reads_outstanding > 0) n++;
			return n;
		}

		/* ---- per-request results from the GPU scheduler (gpu_sched only) ----
		 * Empty unless Config::gpu_sched is on. `rid` is the request's index in the trace,
		 * which is also the sidecar's request id, so these join to a device trace by id
		 * rather than by rank -- a population defined by rank on the dependent variable is
		 * not the population you mean, and this project has paid for that once already. */
		bool SchedHasTtft(uint64_t rid) const { return sched_.HasTtft(rid); }
		double SchedTtftMs(uint64_t rid) const { return sched_.TtftMs(rid); }
		//This request's own load (device wait + copy), charged to the pass. Negative if none.
		double SchedLoadMs(uint64_t rid) const { return sched_.LoadMs(rid); }
		//Running requests evicted to the waiting queue because the KV cache was full.
		uint64_t SchedPreemptions() const { return sched_.Preemptions(); }
		uint32_t SchedPreemptionsOf(uint64_t rid) const { return sched_.PreemptionsOf(rid); }
		const std::vector<double>* SchedStepsMs(uint64_t rid) const { return sched_.StepsMs(rid); }
		uint64_t SchedPasses() const { return sched_.PassCount(); }
		uint64_t SchedAdmitted() const { return sched_.Admitted(); }
		//Nothing sent and nothing resident: every request has finished decoding.
		bool SchedIdle() const { return sched_.Idle(); }
		const GpuSchedRequest* SchedRequest(uint64_t rid) const { return sched_.Request(rid); }
		const std::map<uint64_t, GpuSchedRequest>& SchedRequests() const { return sched_.AllRequests(); }

		//Requests admitted and not yet finished. 0 <= this <= max_concurrent_requests.
		uint32_t InFlight() const { return (uint32_t)in_flight_.size(); }
		/* A run is over when the trace is exhausted AND nothing is still resident. Under
		 * concurrency Exhausted() alone is not enough: the last requests admitted are
		 * still decoding, and their decode puts have not been produced. */
		bool Done() const { return Exhausted() && in_flight_.empty() && decode_pending_.empty(); }
		//Produce every decode put still pending, in time order (end of a --limit run).
		void FlushPendingDecode(std::vector<IoOp>& ops_out) { flushDecode(INT64_MAX, ops_out); }
		/* Lateness bound for a reorder buffer: no op leaves this engine stamped earlier
		 * than (the time it was produced) minus this. */
		time_ns_t MaxLatenessNs() const;

		/* The logical KV stream since the last Take. Empty unless record_kv_events. */
		void TakeKvEvents(std::vector<KvEvent>& out) { out.swap(kv_events_); kv_events_.clear(); }

		/* Layers in the forward pass, resolving the model_layers/layers_stored fallback. */
		uint32_t ModelLayers() const
		{
			return cfg_.model_layers ? cfg_.model_layers : cfg_.layers_stored;
		}

		/* When a prefill write for layer slice `layer` becomes submittable, relative to
		 * the request's arrival.
		 *
		 * A transformer prefill runs LAYER BY LAYER over all tokens, so layer L's KV
		 * exists for every block once layer L completes -- it is not the case that a
		 * block finishes all its layers before the next block starts. Two consequences,
		 * and they are the reason use_layerwise exists:
		 *
		 *   layer-wise   slice L is submittable after layer L runs, so writes begin one
		 *                layer-time in and overlap the rest of the forward pass
		 *   whole-block  the object needs every layer, so nothing is submittable until
		 *                the WHOLE pass finishes
		 *
		 * Stamping both at arrival, as the generator did before, credits whole-block
		 * storage with an overlap only layer-wise storage achieves. */
		time_ns_t WriteSubmitOffset(uint32_t layer) const
		{
			if (cfg_.layer_compute_time <= 0) return 0;
			const uint32_t done = (cfg_.layers_stored > 1)
				? layer + 1                 //layer-wise: this slice is ready after its layer
				: ModelLayers();            //whole-block: after the entire pass
			return (time_ns_t)done * cfg_.layer_compute_time;
		}

		/* One resident block: what is still on the device when the run ends.
		 *
		 * This is the population FIEMAP can see. Comparing a layout against the
		 * generator's first or last N WRITES instead compares different sets -- survivors
		 * are the most recently ACCESSED, not the most recently written, and under LRU
		 * those diverge. Every layout number quoted so far carries that caveat; dumping
		 * the real resident set removes it. */
		struct Resident
		{
			block_id_t id;
			lba_t lba;
			sectors_t sectors;
			uint32_t depth;
			uint32_t tokens;
			time_ns_t last_access;
			uint64_t access_seq;      //LRU position: lower is closer to eviction
			bool ever_read;
			uint16_t placement_hint;
		};

		/* The resident set, in LRU order -- least recently accessed first, so the front
		 * is what the next eviction would take. */
		std::vector<Resident> ResidentSet() const;

		/* Emergent issue-model figures -- predictions, not inputs. Queue delay is what a
		 * supplied --write-latency-us would have been, so comparing it against the
		 * reference's measured submit->issue percentiles is a real test. */
		struct IssueStats
		{
			uint64_t writes{ 0 };
			double queue_mean_us{ 0.0 }, queue_p50_us{ 0.0 }, queue_p90_us{ 0.0 },
				queue_p99_us{ 0.0 }, queue_max_us{ 0.0 };
			double service_mean_us{ 0.0 };
			double in_flight{ 0.0 };      //time-average busy workers over the write span
			/* The dispatcher: how long the submitting thread was inside the put/get path,
			 * and how much of that was synchronous unlinks. Reported even when the queue is
			 * off. */
			time_ns_t dispatch_busy_ns{ 0 };
			uint64_t unlinks{ 0 };
			time_ns_t unlink_ns{ 0 };
		};
		IssueStats GetIssueStats() const;

		const Stats& GetStats() const { return stats_; }
		bool HasCpuTier() const { return cfg_.cpu_tier_bytes > 0; }

		/* Chunks the tier holds by CAPACITY. Not the same as what LMCache achieves: its
		 * host allocator is a first-fit contiguous free list
		 * (memory_management.py:1409), so a large chunk fails once the pool fragments
		 * even while plenty of total bytes are free. Measured on the conversation trace
		 * at 24 MiB chunks and a 5 GB tier, LMCache absorbed 25.6% of reads where this
		 * capacity-only model predicts 100%; at 60 GB both give 100%. So the model is an
		 * UPPER BOUND, and the bound is loose exactly when chunks are large relative to
		 * the pool. CpuTierModelIsOptimistic() flags that regime rather than leaving it
		 * to be discovered. */
		uint64_t CpuTierChunkCapacity() const
		{
			const uint64_t block_bytes = (uint64_t)cfg_.block_tokens * cfg_.kv_bytes_per_token;
			return (cfg_.cpu_tier_bytes && block_bytes) ? cfg_.cpu_tier_bytes / block_bytes : 0;
		}
		bool CpuTierModelIsOptimistic() const
		{
			return HasCpuTier() && CpuTierChunkCapacity() < 1000;
		}
		const TraceLoader::Stats& GetTraceStats() const { return trace_stats_; }
		const BlockAllocator& GetAllocator() const { return allocator_; }
		const Ext4Allocator& GetExt4() const { return ext4_; }
		bool UsesFsModel() const { return cfg_.fs_model == FsModel::EXT4; }
		uint64_t DistinctBlocksResident() const;

	private:
		/* A block written to the device at least once.
		 *
		 * Keyed GLOBALLY by trace hash id, not per session: between 23% and 70% of prefix
		 * hits reference a block last written by a DIFFERENT session, so per-session
		 * block lists would miss most of the reuse the trace contains. */
		struct Block
		{
			lba_t lba{ 0 };        //first extent
			sectors_t sectors{ 0 };//TOTAL footprint across all extents
			/* ALL extents, when the block is fragmented; empty when it is one piece, so
			 * the vector costs nothing until fragmentation is switched on. `lba` and
			 * `sectors` remain the first extent's start and the block's TOTAL footprint,
			 * so every existing reader of those two keeps working. */
			std::vector<std::pair<lba_t, sectors_t>> extents;
			uint32_t tokens{ 0 };
			uint32_t depth{ 0 };
			session_id_t owner{ -1 };
			time_ns_t last_access{ 0 };
			/* When this block becomes READABLE -- not when it was written.
			 * See Config::write_visibility. */
			time_ns_t readable_at{ 0 };
			/* LRU order must come from an access SEQUENCE, not from last_access.
			 *
			 * Mooncake's timestamps are 3-second bins, so 300 requests can carry only ~34
			 * distinct values: ordering ~7,400 blocks by wall-clock time leaves hundreds
			 * tied at every instant, and picking a victim among them is arbitrary rather
			 * than least-recently-used. That degeneracy cost ~45% of the predicted reuse
			 * before this existed. */
			uint64_t access_seq{ 0 };
			/* ---- A5.3 KVGEN-01: when this block's writes have actually landed ----
			 *
			 * One logical block becomes several host writes (layer slices, extents, the
			 * per-command ceiling).  readable_at used to be the MINIMUM over their
			 * completions, so the FIRST write made the whole block readable -- measured, a
			 * two-command block read back after 4 of its 8 sectors had landed.  The block
			 * now owes a COUNT, and only the last write of the current generation clears
			 * it.  `write_generation` separates a re-put from the writes of the set it
			 * replaced, so a completion that belongs to an older set cannot satisfy a
			 * newer one. */
			uint32_t writes_outstanding{ 0 };
			uint64_t write_generation{ 0 };
			time_ns_t write_completed_max{ 0 };
			bool write_failed{ false };
			uint16_t placement_hint{ 0 };
			bool resident{ false };
			bool ever_read{ false };
		};

		/* ---- stage 4: an LRU over the host-memory tier ----
		 *
		 * LMCache's LocalCPUBackend evicts LRU (cache_policy defaults to "LRU"), so this
		 * is the same policy rather than a stand-in. Kept as a list plus an index so a
		 * touch is O(1): the tier holds thousands of chunks at 774 KiB and a linear scan
		 * per access would dominate the run.
		 *
		 * Membership is by block id, and bytes are counted from the block's stored size,
		 * so a tier sized in bytes holds a number of chunks that depends on the chunk
		 * size -- which is exactly the effect the two measured absorption points differ
		 * on. */
		/* Regions the allocator needs: one per concurrent writer stream in stream mode,
		 * otherwise the layout's own partition count. */
		uint32_t allocatorPartitions() const
		{
			return cfg_.write_streams > 1
				? std::max(cfg_.write_streams, cfg_.partitions) : cfg_.partitions;
		}

		bool cpuTierContains(block_id_t id) const;
		void cpuTierTouch(block_id_t id, uint64_t bytes);   //insert or move to MRU
		/* `now` is the time of the access that caused the touch: a tier eviction is an
		 * event in the kvops stream and a stream row with t=0 sorts before the run. */
		void cpuTierEvictTo(uint64_t budget);
		void cpuTierDrop(block_id_t id);                    //block died on the device too

		//The GPU tier: same LRU shape as the CPU tier, one level up, reads only.
		bool gpuTierContains(block_id_t id) const { return gpu_index_.find(id) != gpu_index_.end(); }
		void gpuTierTouch(block_id_t id, uint64_t bytes, time_ns_t now);
		std::list<block_id_t> gpu_lru_;
		std::unordered_map<block_id_t, std::pair<std::list<block_id_t>::iterator, uint64_t>> gpu_index_;
		uint64_t gpu_bytes_{ 0 };

		/* One put, shared by prefill and decode: dedup check, LRU eviction with its unlink
		 * cost, placement, the write op, admission to the tiers. `now` is the dispatcher
		 * clock and advances by what the caller pays. */
		void putBlock(const TraceRequest& req, uint64_t rid, block_id_t key, uint32_t depth,
			uint32_t tokens, bool is_tail, OpKind kind, time_ns_t& now, std::vector<IoOp>& out);

		//Decode puts scheduled for later, ordered by time (a min-heap).
		struct DecodePut
		{
			time_ns_t time; uint64_t rid; size_t req_index; block_id_t key; uint32_t depth;
			bool operator>(const DecodePut& o) const
			{
				return time != o.time ? time > o.time : rid > o.rid;
			}
		};
		std::vector<DecodePut> decode_pending_;
		void scheduleDecode(const TraceRequest& req, size_t req_index, uint64_t rid, time_ns_t dispatch);
		void flushDecode(time_ns_t upto, std::vector<IoOp>& out);
		void prepareDecode();
		/* key of a block -> (first request index it appears in, key of its child at the
		 * next depth), for the lookahead that names a decode chunk. */
		/* parent key -> (request index, child key) for EVERY occurrence in the trace, in
		 * ascending request order, including the chain root's children at depth 0. The
		 * first version kept only each continuation's FIRST occurrence and omitted the
		 * root, so a decode lookahead could not name a continuation that had been seen
		 * before the current request -- and never named anything at all for a request
		 * whose decode starts in chunk 0 (fixed 2026-09-09). */
		std::unordered_map<block_id_t, std::vector<std::pair<size_t, block_id_t>>> children_;
		bool decode_prepared_{ false };
		std::unordered_map<block_id_t, uint8_t> decode_written_;   //keys produced by decode

		std::vector<KvEvent> kv_events_;
		void kvEvent(time_ns_t t, KvOp op, uint64_t rid, block_id_t id, uint32_t depth,
			uint32_t tokens, uint64_t bytes, KvTier src, KvTier dst)
		{
			if (!cfg_.record_kv_events) return;
			KvEvent e; e.time = t; e.op = op; e.request_id = rid; e.block_id = id;
			e.depth = depth; e.tokens = tokens; e.bytes = bytes; e.src = src; e.dst = dst;
			kv_events_.push_back(e);
		}

		/* Evicts least-recently-used device blocks until `need` sectors fit under the
		 * capacity bound, emitting EVICT_TRIM for each. Only used when eviction == LRU;
		 * ARENA_WRAP leaves displacement to the allocator's cursor. Returns the synchronous
		 * unlink cost the submitting thread pays for those evictions (Config::unlink_*). */
		time_ns_t evictLruFor(sectors_t need, time_ns_t now, std::vector<IoOp>& out);
		/* The RETENTION bound in sectors: what the cache keeps, not the address space it
		 * has. Falls back to the arena when unset, which is the old single-arena model. */
		uint64_t deviceCapacitySectors() const
		{
			if (cfg_.retention_bytes) {
				return cfg_.retention_bytes / kSectorBytes;
			}
			return (uint64_t)(arena_end_ - arena_start_);
		}
		/* Simulated storage executor: one next-free timestamp per worker. FIFO across
		 * io_threads servers, which is the MEASURED discipline -- rho(submit order, issue
		 * order) is +1.0000 on all four traces with a maximum rank displacement of 3, so the
		 * pool picks up strictly in submit order. */
		std::vector<time_ns_t> exec_free_;
		uint64_t q_n_{ 0 };
		time_ns_t q_sum_{ 0 };
		time_ns_t svc_sum_{ 0 };
		std::vector<time_ns_t> q_delays_;
		/* The dispatcher clock: when the caching layer's submitting thread is next free.
		 * INT64_MIN until the first request, so max(now, dispatch_free_) is `now`. */
		time_ns_t dispatch_free_{ INT64_MIN };
		time_ns_t dispatch_busy_{ 0 };
		uint64_t unlinks_{ 0 };
		time_ns_t unlink_ns_total_{ 0 };
		//Cost of one synchronous unlink in the put path: overhead + bytes / bandwidth.
		time_ns_t unlinkNs(uint64_t bytes) const;
		//Cost of one blocking restore read on the dispatcher: Config::read_svc_*.
		time_ns_t readServiceNs(uint64_t bytes) const;
		bool queueOn() const
		{
			return write_visibility_is_on_completion() && cfg_.svc_bandwidth_mbps > 0.0;
		}
		bool write_visibility_is_on_completion() const
		{
			return cfg_.write_visibility == WriteVisibility::ON_COMPLETION;
		}
		time_ns_t serviceNs(uint64_t bytes) const;
		time_ns_t scheduleWrite(time_ns_t submit, uint64_t bytes);
		uint64_t resident_sectors_{ 0 };
		uint64_t access_clock_{ 0 };        //monotonic, ticks on every touch
		uint64_t write_stream_rr_{ 0 };     //round-robin over concurrent writer streams
		/* Seeded, so a run is reproducible and Reset() replays the same fragmentation --
		 * the engine's determinism guarantee covers this too. */
		std::mt19937_64 frag_engine_{ 7 };
		std::uniform_real_distribution<double> frag_dist_{ 0.0, 1.0 };
		double frag_rng_() { return frag_dist_(frag_engine_); }

		std::list<block_id_t> cpu_lru_;                     //front = MRU
		std::unordered_map<block_id_t, std::pair<std::list<block_id_t>::iterator, uint64_t>>
			cpu_index_;
		uint64_t cpu_bytes_{ 0 };

		/* A block's extents, as one piece when it is not fragmented. Callers walk this
		 * rather than (lba, sectors) whenever they need real addresses, because a layer
		 * slice can straddle two extents. */
		static std::vector<std::pair<lba_t, sectors_t>> extentsOf(const Block& b)
		{
			if (!b.extents.empty()) return b.extents;
			return { { b.lba, b.sectors } };
		}

		/* The identity of block d in this request, under the configured scheme. Every
		 * lookup, allocation and emitted id goes through here so the two schemes cannot
		 * diverge by accident. */
		/* Resident blocks ordered by recency, so eviction picks a victim in O(log n)
		 * instead of scanning every block ever written.
		 *
		 * The scan it replaces was O(all blocks) per eviction -- 477,749 entries walked
		 * 588,311 times on qwen_coder -- and its real cost depended on heap layout, not
		 * on the count: libstdc++ threads one node list through the whole table, so
		 * dense keys traverse with cache locality and well-mixed ones do not. Switching
		 * block identity to a prefix chain therefore made emission 5.5x slower for
		 * byte-identical output, 17.4 min against 95.1 min.
		 *
		 * Equivalent by construction rather than by argument: access_seq comes from a
		 * strictly increasing counter, so the smallest key here IS the minimum
		 * access_seq among resident blocks, which is exactly what the scan computed. */
		std::map<uint64_t, block_id_t> resident_by_seq_;

		void setResident(block_id_t id, Block& b, bool now_resident)
		{
			if (b.resident == now_resident) return;
			if (now_resident) resident_by_seq_[b.access_seq] = id;
			else              resident_by_seq_.erase(b.access_seq);
			b.resident = now_resident;
		}

		/* Move a block to the most-recent end. A block hit only in the host tier is not
		 * resident on the device, so it must not enter the index. */
		void touchRecency(block_id_t id, Block& b)
		{
			if (b.resident) resident_by_seq_.erase(b.access_seq);
			b.access_seq = ++access_clock_;
			if (b.resident) resident_by_seq_[b.access_seq] = id;
		}

		block_id_t keyAt(const TraceRequest& req, size_t d) const
		{
			return cfg_.block_identity == BlockIdentity::PREFIX_CHAIN
				&& d < req.chain_ids.size() ? req.chain_ids[d] : req.hash_ids[d];
		}

		size_t resolveHitDepth(const TraceRequest& req, time_ns_t now) const;
		/* Both take the DISPATCHER clock by reference and advance it: each blocking read
		 * and each put costs the submitting thread time, and the next op is stamped after
		 * it. With every dispatch cost zero the clock never moves and every op of the
		 * request carries the same time, as before. */
		void emitRestoreReads(const TraceRequest& req, uint64_t rid, size_t hit_depth,
			time_ns_t& now, std::vector<IoOp>& out);
		void emitWrites(const TraceRequest& req, uint64_t rid, size_t from_depth,
			time_ns_t& now, std::vector<IoOp>& out);
		void emitWrites(const TraceRequest& req, uint64_t rid, size_t from_depth,
			size_t to_depth, time_ns_t& now, std::vector<IoOp>& out);
		void emitBlockIo(const Block& b, block_id_t id, uint32_t depth, OpType type,
			OpKind kind, uint64_t rid, const TraceRequest& req, time_ns_t now,
			std::vector<IoOp>& out);
		void applyRetention(time_ns_t now, std::vector<IoOp>& out);
		void dropEvicted(const std::vector<BlockAllocator::Eviction>& evicted, time_ns_t now);
		/* Everything a run accumulates, cleared in ONE place: Configure() and Reset() both
		 * call it. Reset() used to clear its own subset and had missed every tier and decode
		 * member added in 2026-09-08, so a second run on one object started with the first
		 * run's GPU tier and decode queue (fixed 2026-09-09). */
		void clearRunState();

		Config cfg_;
		lba_t arena_start_{ 0 };
		lba_t arena_end_{ 0 };
		BlockAllocator allocator_;
		Ext4Allocator ext4_;
		//sectors per filesystem block under the EXT4 model (alloc_granularity / 512)
		uint32_t fsSectorsPerBlock() const
		{
			return std::max<uint32_t>(1u, (cfg_.alloc_granularity ? cfg_.alloc_granularity : kSectorBytes) / kSectorBytes);
		}
		void fsFree(const Block& b, time_ns_t now);
		void configureFsModel();

		std::vector<TraceRequest> requests_;
		TraceLoader::Stats trace_stats_;
		size_t next_request_{ 0 };
		uint64_t request_limit_{ 0 };            //SetRequestLimit; 0 = no limit

		/* ---- request-level concurrency (max_concurrent_requests != 0) ----
		 *
		 * A request is ADMITTED when a slot is free, issues its restore reads, waits for
		 * every one of them to complete, then holds the slot for prefill and decode. The
		 * reads it is waiting on are counted down by CompleteRead(); with no closed-loop
		 * caller the engine completes them itself at the analytic stage-6 read time, so
		 * the same code path serves both and an open-loop run is still meaningful. */
		struct InFlightRequest
		{
			time_ns_t admitted{ 0 };
			time_ns_t reads_done{ 0 };     //max completion over the request's restore reads
			uint32_t reads_outstanding{ 0 };
			uint64_t computed_tokens{ 0 }; //tokens prefill must actually compute
			uint32_t out_tokens{ 0 };
			size_t index{ 0 };             //index into requests_, for scheduleDecode
			time_ns_t finish_at{ 0 };      //its entry in finish_, so a refinement can erase it
			/* DISTINCT chunks this request fetched from storage. Not the same as
			 * reads_outstanding, which counts device COMMANDS: max_sectors_per_io splits
			 * one chunk into several. The connector cost is per chunk. */
			uint64_t restored_chunks{ 0 };
			uint64_t input_tokens{ 0 };
			/* gpu_sched only: decided at the pass that first schedules the request. */
			bool reads_failed{ false };   //a restore this request needed did not land
			bool looked_up{ false };
			size_t hit_depth{ 0 };
			size_t written_depth{ 0 };     //next chunk depth to store; advances pass by pass
		};
		std::map<uint64_t, InFlightRequest> in_flight_;   //request id -> its state
		std::map<uint64_t, uint64_t> read_owner_;  //io_id -> request id, for CompleteRead
		/* (finish time, request id), earliest first. A completion frees a slot. */
		std::set<std::pair<time_ns_t, uint64_t>> finish_;

		//Admission and completion, both no-ops when max_concurrent_requests is 0.
		bool SlotFree() const
		{
			return cfg_.max_concurrent_requests == 0
				|| in_flight_.size() < cfg_.max_concurrent_requests;
		}
		time_ns_t NextFinish() const
		{
			return finish_.empty() ? 0 : finish_.begin()->first;
		}
		void scheduleFinish(uint64_t rid, InFlightRequest& r);
		bool finishRequest(std::vector<IoOp>& ops_out);
		/* Run the GPU scheduler until it does something that takes time, then move the
		 * engine's clock to its clock and retire whatever it finished. Returns false when
		 * it is BLOCKED on a restore the device has not completed -- the only correct
		 * answer there is to wait, because inventing a completion time is precisely the
		 * open loop this exists to replace. */
		time_ns_t nextEventOr(time_ns_t none) const;
		bool stepScheduler(std::vector<IoOp>& ops_out);
		void sendToScheduler(uint64_t rid, InFlightRequest& r);
		void lookupForScheduler(uint64_t rid, time_ns_t t, std::vector<IoOp>& out);
		void loadForScheduler(uint64_t rid, time_ns_t at, std::vector<IoOp>& out);
		void storeForScheduler(std::vector<IoOp>& out);
		bool nextEventScheduled(std::vector<IoOp>& ops_out);
		GpuScheduler sched_;
		/* Simulation time of the last event processed. A request that arrived while every
		 * slot was busy is admitted the moment one frees, not retroactively at its arrival,
		 * so NextRequest() is called at max(arrival, now_). */
		time_ns_t now_{ 0 };
		uint64_t complete_write_applied_{ 0 }, complete_write_missed_{ 0 }, complete_write_first_{ 0 };
		uint64_t complete_write_stale_{ 0 }, complete_write_failed_{ 0 };
		uint64_t complete_read_missed_{ 0 }, complete_read_failed_{ 0 };
		/* io_id -> (block, generation) for every host write in flight.  Mirrors
		 * read_owner_, and is what makes a duplicate or stale completion identifiable. */
		std::unordered_map<uint64_t, std::pair<block_id_t, uint64_t>> write_owner_;
		mutable uint64_t miss_absent_{ 0 }, miss_unreadable_{ 0 }, miss_deficit_never_{ 0 };
		mutable time_ns_t miss_deficit_max_{ 0 };

		std::unordered_map<block_id_t, Block> blocks_;
		std::unordered_map<lba_t, block_id_t> lba_to_block_;

		uint64_t next_io_id_{ 1 };
		Stats stats_;
	};
}

#endif // !KVGEN_WORKLOAD_H
