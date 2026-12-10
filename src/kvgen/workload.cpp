#include "kvgen/workload.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <algorithm>
#include <functional>
#include <stdexcept>

namespace kvgen
{
	void KvWorkload::Configure(const Config& cfg, lba_t arena_start, lba_t arena_end)
	{
		if (cfg.kv_bytes_per_token == 0) {
			throw std::runtime_error("KvWorkload: kv_bytes_per_token must be non-zero");
		}
		if (cfg.block_tokens == 0) {
			throw std::runtime_error("KvWorkload: block_tokens must be non-zero");
		}
		if (arena_end <= arena_start) {
			throw std::runtime_error("KvWorkload: empty arena");
		}
		if (cfg.max_output_tokens && cfg.force_output_tokens) {
			/* One says "no more than", the other says "exactly". Applying both would
			 * silently make the cap dead, and a dead knob in a class-B slot is how a
			 * declared input stops describing the deployment. */
			throw std::runtime_error(
				"KvWorkload: max_output_tokens and force_output_tokens are exclusive");
		}
		if (cfg.gpu_sched) {
			/* Every term of a forward pass is a DIVISOR or an addend that decides the
			 * clock, so a zero in one of them does not degrade the model -- it produces
			 * `inf` and every TTFT in the run comes out infinite. The first closed-loop
			 * run did exactly that, because the flow handed the scheduler the scalar
			 * residency knob (default 0) where it wanted its own class-C constant. */
			if (cfg.max_concurrent_requests == 0) {
				throw std::runtime_error("KvWorkload: gpu_sched needs max_concurrent_requests");
			}
			if (!(cfg.sched.prefill_tokens_per_s > 0.0)) {
				throw std::runtime_error("KvWorkload: gpu_sched needs sched.prefill_tokens_per_s > 0");
			}
			if (!(cfg.sched.decode_base_ms > 0.0)) {
				throw std::runtime_error("KvWorkload: gpu_sched needs sched.decode_base_ms > 0");
			}
			if (cfg.sched.token_budget == 0) {
				throw std::runtime_error("KvWorkload: gpu_sched needs sched.token_budget > 0");
			}
		}
		cfg_ = cfg;
		cfg_.layers_stored = std::max(1u, cfg_.layers_stored);
		if (cfg_.max_sectors_per_io == 0 || cfg_.max_sectors_per_io > kMaxSectorsPerCommand) {
			//NVMe encodes length in 16 bits, so a command cannot exceed 65,535 sectors.
			cfg_.max_sectors_per_io = kMaxSectorsPerCommand;
		}
		arena_start_ = arena_start;
		arena_end_ = arena_end;
		allocator_.Configure(cfg_.layout, arena_start, arena_end, allocatorPartitions(),
			/* In stream mode the region count IS the stream count: each concurrent
			 * writer needs its own region to append into, so passing the layout's
			 * partition count (1 for LOG_ARENA) would leave every stream sharing one
			 * cursor and change nothing. */
			cfg_.sectors_per_zone, cfg_.reuse_freed_space,
			cfg_.occupancy, cfg_.write_streams > 1, cfg_.free_hold,
			cfg_.reloc_p, (uint64_t)cfg_.frag_seed);
		clearRunState();
	}

	/* One place, called by Configure() and Reset() both. Anything a run accumulates is
	 * cleared here or it will be missed by one of the two -- which is exactly what happened
	 * to the tier and decode state added on 2026-09-08. */
	void KvWorkload::clearRunState()
	{
		exec_free_.assign(std::max(1u, cfg_.io_threads), 0);
		q_n_ = 0; q_sum_ = 0; svc_sum_ = 0; q_delays_.clear();
		dispatch_free_ = INT64_MIN; dispatch_busy_ = 0; unlinks_ = 0; unlink_ns_total_ = 0;
		configureFsModel();
		blocks_.clear();
		write_owner_.clear();
		resident_by_seq_.clear();
		lba_to_block_.clear();
		cpu_lru_.clear();
		cpu_index_.clear();
		cpu_bytes_ = 0;
		gpu_lru_.clear();
		gpu_index_.clear();
		gpu_bytes_ = 0;
		decode_pending_.clear();
		children_.clear();
		decode_prepared_ = false;
		decode_written_.clear();
		kv_events_.clear();
		resident_sectors_ = 0;
		access_clock_ = 0;
		write_stream_rr_ = 0;
		frag_engine_.seed((uint64_t)cfg_.frag_seed);
		next_io_id_ = 1;
		/* The 2026-09-11 concurrency members were missed here exactly as the 2026-09-08
		 * tier and decode members had been: Reset() left in_flight_ populated, finish_
		 * holding a dead request's entry and now_ at the end of the previous run, so a
		 * second run on one object started with slots already taken and its clock in the
		 * future. Only tests/test_workload.cpp calls Reset() today, and its Reset arm ran
		 * unbounded, which is why nothing caught it. The test now has a concurrent arm. */
		in_flight_.clear();
		read_owner_.clear();
		finish_.clear();
		now_ = 0;
		if (cfg_.gpu_sched) {
			sched_.Configure(cfg_.sched, cfg_.max_concurrent_requests);
		} else {
			sched_.Reset();
		}
		stats_ = Stats{};
	}

	void KvWorkload::Reset()
	{
		allocator_.Configure(cfg_.layout, arena_start_, arena_end_, allocatorPartitions(),
			/* In stream mode the region count IS the stream count: each concurrent
			 * writer needs its own region to append into, so passing the layout's
			 * partition count (1 for LOG_ARENA) would leave every stream sharing one
			 * cursor and change nothing. */
			cfg_.sectors_per_zone, cfg_.reuse_freed_space,
			cfg_.occupancy, cfg_.write_streams > 1, cfg_.free_hold,
			cfg_.reloc_p, (uint64_t)cfg_.frag_seed);
		clearRunState();
		next_request_ = 0;
	}

	void KvWorkload::configureFsModel()
	{
		if (cfg_.fs_model != FsModel::EXT4) return;
		Ext4Params p = cfg_.fs_ext4;
		p.block_bytes = cfg_.alloc_granularity ? cfg_.alloc_granularity : 4096;
		p.group_blocks = 8u * p.block_bytes;          //one block bitmap block covers the group
		if (p.total_blocks == 0) {
			/* The arena IS the device: groups are laid over it and the journal and flex-group
			 * metadata are carved out of it, so every emitted address stays inside the declared
			 * arena. Passing df's usable size rather than the device size (2.3% smaller on the
			 * 80 GB arena) shrinks the modelled filesystem by that much and nothing else. */
			p.total_blocks = (uint64_t)(arena_end_ - arena_start_) * kSectorBytes / p.block_bytes;
		}
		ext4_.Configure(p);
	}

	void KvWorkload::fsFree(const Block& b, time_ns_t now)
	{
		const uint32_t spb = fsSectorsPerBlock();
		std::vector<Ext4Allocator::Piece> pieces;
		for (const auto& e : extentsOf(b)) pieces.push_back({ (uint64_t)e.first / spb, (uint32_t)(e.second / spb) });
		ext4_.FreeFile(pieces, now);
	}

	void KvWorkload::LoadTrace(const std::string& path, TraceFormat format,
		ArrivalModel model, int seed, double time_scale)
	{
		requests_ = TraceLoader::Load(path, format, cfg_.block_tokens, model, seed,
			time_scale, trace_stats_);
		/* Clamp here rather than at each use, so the cap reaches slot occupancy AND decode
		 * puts consistently: a driver that stops at max_tokens produces neither the later
		 * decode time nor the later decode KV. */
		if (cfg_.max_output_tokens) {
			for (auto& r : requests_) {
				if (r.output_tokens > cfg_.max_output_tokens)
					r.output_tokens = cfg_.max_output_tokens;
			}
		}
		if (cfg_.force_output_tokens) {
			for (auto& r : requests_) r.output_tokens = cfg_.force_output_tokens;
		}
		next_request_ = 0;
	}

	uint64_t KvWorkload::DistinctBlocksResident() const
	{
		uint64_t n = 0;
		for (const auto& kv : blocks_) {
			if (kv.second.resident) ++n;
		}
		return n;
	}

	size_t KvWorkload::resolveHitDepth(const TraceRequest& req, time_ns_t now) const
	{
		/* A prefix cache can only load a CONTIGUOUS prefix. A block deeper in the chain
		 * may be resident and still unusable, because attention needs everything before
		 * it in GPU memory. So the hit depth is the position of the FIRST MISS, not a
		 * count of resident blocks. */
		size_t depth = 0;
		while (depth < req.hash_ids.size()) {
			auto it = blocks_.find(keyAt(req, depth));
			/* Resident is not the same as READABLE. Under ON_COMPLETION a block whose
			 * write has not landed yet is a miss -- which is what the reference does, and
			 * the reason it hit 11.18% where a synchronous model said 13.93%. */
			bool on_device = (it != blocks_.end() && it->second.resident);
			if (on_device && cfg_.write_visibility == WriteVisibility::ON_COMPLETION
				&& now < it->second.readable_at) {
				on_device = false;
			}
			/* Stage 4. The two tiers are INDEPENDENT in LMCache -- get walks the backends
			 * and returns on the first hit -- so a block the device has already evicted is
			 * still a hit while host memory holds it. Requiring device residency here
			 * would understate the hit ratio exactly when the tier is doing most work. */
			const bool in_memory = (cfg_.cpu_tier_bytes > 0
				&& cpuTierContains(keyAt(req, depth)));
			//The GPU tier sits above LMCache: vLLM reuses from it without a lookup.
			const bool in_gpu = (cfg_.gpu_tier_bytes > 0 && gpuTierContains(keyAt(req, depth)));
			if (!on_device && !in_memory && !in_gpu) {
				if (it != blocks_.end() && it->second.resident) {
					miss_unreadable_++;
					if (it->second.readable_at == INT64_MAX) miss_deficit_never_++;
					else if (it->second.readable_at - now > miss_deficit_max_)
						miss_deficit_max_ = it->second.readable_at - now;
				} else miss_absent_++;
				break;
			}
			++depth;
		}
		return depth;
	}

	void KvWorkload::dropEvicted(const std::vector<BlockAllocator::Eviction>& evicted, time_ns_t now)
	{
		for (const BlockAllocator::Eviction& e : evicted) {
			auto lit = lba_to_block_.find(e.start_lba);
			if (lit == lba_to_block_.end()) {
				continue;
			}
			auto bit = blocks_.find(lit->second);
			if (bit != blocks_.end() && bit->second.resident) {
				setResident(lit->second, bit->second, false);
				stats_.blocks_evicted++;
				/* Overwritten by the arena cursor: an eviction the host never decided. It
				 * still happens AT the write that overwrote it -- stamping it 0 put the row
				 * before the whole run in kvops.csv (fixed 2026-09-09). */
				kvEvent(now, KvOp::EVICT, 0, lit->second, bit->second.depth, bit->second.tokens,
					(uint64_t)bit->second.sectors * kSectorBytes, KvTier::DISK, KvTier::NONE);
				if (!bit->second.ever_read) {
					stats_.blocks_evicted_unread++;
				}
			}
			lba_to_block_.erase(lit);
		}
	}

	void KvWorkload::emitBlockIo(const Block& b, block_id_t id, uint32_t depth,
		OpType type, OpKind kind, uint64_t rid, const TraceRequest& req,
		time_ns_t now, std::vector<IoOp>& out)
	{
		/* Under layer-wise storage one logical block becomes one I/O per layer. Each
		 * layer slice also gets its OWN deadline, one layer-compute-time apart, because
		 * layer L's KV is only needed when layer L runs. */
		const sectors_t per_layer = std::max<sectors_t>(1u, b.sectors / cfg_.layers_stored);
		const auto exts = extentsOf(b);

		/* Map a LOGICAL range inside the block onto physical pieces. A block's logical
		 * bytes are the concatenation of its extents, so a layer slice can straddle two
		 * of them and become two operations at unrelated addresses -- which is the whole
		 * point of modelling fragmentation. Unfragmented blocks take the single-extent
		 * path and behave exactly as before. */
		auto mapRange = [&exts](sectors_t logical_off, sectors_t len,
			std::vector<std::pair<lba_t, sectors_t>>& pieces) {
			pieces.clear();
			sectors_t cursor = logical_off, remaining = len;
			for (const auto& e : exts) {
				if (cursor >= e.second) { cursor -= e.second; continue; }
				const sectors_t take = std::min<sectors_t>(e.second - cursor, remaining);
				pieces.emplace_back(e.first + cursor, take);
				remaining -= take;
				cursor = 0;
				if (remaining == 0) break;
			}
		};
		std::vector<std::pair<lba_t, sectors_t>> pieces;

		for (uint32_t L = 0; L < cfg_.layers_stored; ++L) {
			const sectors_t logical_off = (sectors_t)((lba_t)L * per_layer);
			const sectors_t span = (L + 1 == cfg_.layers_stored)
				? (b.sectors - per_layer * (cfg_.layers_stored - 1))
				: per_layer;
			mapRange(logical_off, span, pieces);

			time_ns_t deadline = 0;
			if (cfg_.ttft_budget > 0 && kind == OpKind::RESTORE_READ) {
				deadline = now + cfg_.ttft_budget + (time_ns_t)L * cfg_.layer_compute_time;
			}

			/* Stage 6, submission side. A restore read is needed BEFORE the pass can run,
			 * so it is submitted at arrival and outranks writes. A prefill write cannot be
			 * submitted until the forward pass has produced that data -- see
			 * WriteSubmitOffset for why layer-wise and whole-block differ here. Trims are
			 * housekeeping: submitted immediately, lowest priority. */
			time_ns_t submit = now;
			uint8_t prio = 0;
			switch (kind) {
			case OpKind::RESTORE_READ:
				prio = 0;                              //blocks the forward pass
				break;
			case OpKind::PREFILL_WRITE:
			case OpKind::DECODE_WRITE:
				submit = now + WriteSubmitOffset(L);
				prio = 1;                              //must land, but nothing waits on it
				break;
			case OpKind::EVICT_TRIM:
				prio = 2;                              //pure housekeeping
				break;
			/* The MoE branch appended three expert kinds to OpKind (io_op.h).  This is
			 * the KV engine and it emits none of them, so reaching here means an
			 * expert op was produced by the wrong engine -- named explicitly rather
			 * than left to fall through to submit=now/prio=0, which is RESTORE_READ's
			 * schedule and would have quietly given an expert read the priority of a
			 * KV restore.  Unreachable today; stated so that it stays unreachable. */
			case OpKind::EXPERT_DEMAND_READ:
			case OpKind::EXPERT_PREFETCH_READ:
			case OpKind::EXPERT_STAGE_WRITE:
				throw std::runtime_error(std::string("KvWorkload: the KV engine does not "
					"emit expert operations, but was asked to schedule ") + ToString(kind));
			}

			//Split to respect the interface's per-command transfer ceiling.
			for (const auto& piece : pieces) {
			sectors_t remaining = piece.second;
			lba_t cursor = piece.first;
			while (remaining > 0) {
				const sectors_t chunk = std::min(remaining, cfg_.max_sectors_per_io);
				IoOp op;
				op.time = submit;
				op.lba = cursor;
				op.sectors = chunk;
				op.type = type;
				op.io_id = next_io_id_++;
				op.kind = kind;
				op.request_id = rid;
				op.session_id = req.session_id;
				op.turn = req.turn;
				op.block_id = id;
				op.block_depth = depth;
				op.layer = (uint16_t)L;
				op.tokens_in_block = b.tokens;
				op.placement_hint = b.placement_hint;
				op.deadline = deadline;
				op.priority = prio;
				out.push_back(op);

				const uint64_t bytes = (uint64_t)chunk * kSectorBytes;
				if (type == OpType::READ) {
					stats_.read_ops++; stats_.read_bytes += bytes;
				} else if (type == OpType::WRITE) {
					stats_.write_ops++; stats_.write_bytes += bytes;
				}
				cursor += chunk;
				remaining -= chunk;
			}
			}
		}
	}

	bool KvWorkload::cpuTierContains(block_id_t id) const
	{
		return cpu_index_.find(id) != cpu_index_.end();
	}

	void KvWorkload::cpuTierTouch(block_id_t id, uint64_t bytes)
	{
		if (cfg_.cpu_tier_bytes == 0) return;

		auto it = cpu_index_.find(id);
		if (it != cpu_index_.end()) {
			cpu_lru_.splice(cpu_lru_.begin(), cpu_lru_, it->second.first);   //-> MRU
			return;
		}
		/* A single object larger than the whole tier can never be resident. Admitting it
		 * would evict everything and then not fit, so decline instead -- LMCache's
		 * allocator likewise fails the allocation rather than emptying the tier. */
		if (bytes > cfg_.cpu_tier_bytes) return;

		cpuTierEvictTo(cfg_.cpu_tier_bytes - bytes);
		cpu_lru_.push_front(id);
		cpu_index_.emplace(id, std::make_pair(cpu_lru_.begin(), bytes));
		cpu_bytes_ += bytes;
		stats_.cpu_tier_bytes_resident = cpu_bytes_;
	}

	void KvWorkload::cpuTierEvictTo(uint64_t budget)
	{
		while (cpu_bytes_ > budget && !cpu_lru_.empty()) {
			const block_id_t victim = cpu_lru_.back();
			auto it = cpu_index_.find(victim);
			if (it != cpu_index_.end()) {
				cpu_bytes_ -= it->second.second;
				cpu_index_.erase(it);
			}
			cpu_lru_.pop_back();
			stats_.cpu_tier_evictions++;
		}
		stats_.cpu_tier_bytes_resident = cpu_bytes_;
	}

	void KvWorkload::cpuTierDrop(block_id_t id)
	{
		auto it = cpu_index_.find(id);
		if (it == cpu_index_.end()) return;
		cpu_bytes_ -= it->second.second;
		cpu_lru_.erase(it->second.first);
		cpu_index_.erase(it);
		stats_.cpu_tier_bytes_resident = cpu_bytes_;
	}

	void KvWorkload::gpuTierTouch(block_id_t id, uint64_t bytes, time_ns_t now)
	{
		if (cfg_.gpu_tier_bytes == 0) return;
		auto it = gpu_index_.find(id);
		if (it != gpu_index_.end()) {
			gpu_lru_.splice(gpu_lru_.begin(), gpu_lru_, it->second.first);
			return;
		}
		if (bytes > cfg_.gpu_tier_bytes) return;
		while (gpu_bytes_ + bytes > cfg_.gpu_tier_bytes && !gpu_lru_.empty()) {
			const block_id_t victim = gpu_lru_.back();
			auto v = gpu_index_.find(victim);
			if (v != gpu_index_.end()) {
				gpu_bytes_ -= v->second.second;
				kvEvent(now, KvOp::EVICT, 0, victim, 0, 0, v->second.second, KvTier::GPU, KvTier::NONE);
				gpu_index_.erase(v);
			}
			gpu_lru_.pop_back();
			stats_.gpu_tier_evictions++;
		}
		gpu_lru_.push_front(id);
		gpu_index_.emplace(id, std::make_pair(gpu_lru_.begin(), bytes));
		gpu_bytes_ += bytes;
	}

	void KvWorkload::emitRestoreReads(const TraceRequest& req, uint64_t rid,
		size_t hit_depth, time_ns_t& now, std::vector<IoOp>& out)
	{
		for (size_t d = 0; d < hit_depth; ++d) {
			const uint64_t chunk_bytes = (uint64_t)cfg_.block_tokens * cfg_.kv_bytes_per_token;
			/* Stage 4b, the GPU tier. vLLM finds the block in its own prefix cache and
			 * never asks LMCache: no lookup reaches the caching layer, no tier below is
			 * touched, nothing is promoted. The reuse still counts as a hit. */
			if (cfg_.gpu_tier_bytes > 0 && gpuTierContains(keyAt(req, d))) {
				gpuTierTouch(keyAt(req, d), chunk_bytes, now);
				stats_.gpu_tier_hits++;
				stats_.unattributed_hits++;
				stats_.block_hits++;
				auto git = blocks_.find(keyAt(req, d));
				const uint32_t toks = git != blocks_.end() ? git->second.tokens : cfg_.block_tokens;
				if (git != blocks_.end() && decode_written_.count(keyAt(req, d))) {
					stats_.decode_blocks_read_back++;
					decode_written_.erase(keyAt(req, d));
				}
				kvEvent(now, KvOp::GET, rid, keyAt(req, d), (uint32_t)d, toks,
					(uint64_t)toks * cfg_.kv_bytes_per_token, KvTier::GPU, KvTier::GPU);
				continue;
			}
			if (cfg_.gpu_tier_bytes > 0) stats_.gpu_tier_misses++;
			auto it = blocks_.find(keyAt(req, d));
			if (it == blocks_.end()) {
				/* Resolved as a hit by host memory alone: the device never had it, or has
				 * already dropped it. No device I/O, and no Block to attribute, but the
				 * reuse is real and must be counted or the achieved hit ratio would
				 * disagree with resolveHitDepth. */
				if (cfg_.cpu_tier_bytes > 0 && cpuTierContains(keyAt(req, d))) {
					stats_.cpu_tier_hits++;
					stats_.unattributed_hits++;
					stats_.block_hits++;
					kvEvent(now, KvOp::GET, rid, keyAt(req, d), (uint32_t)d, cfg_.block_tokens,
						chunk_bytes, KvTier::CPU, KvTier::GPU);
					gpuTierTouch(keyAt(req, d), chunk_bytes, now);
				}
				continue;
			}
			Block& b = it->second;
			if (decode_written_.count(keyAt(req, d))) {
				stats_.decode_blocks_read_back++;
				decode_written_.erase(keyAt(req, d));
			}

			/* Attribute the hit by PROVENANCE: was this block written by the same
			 * conversation that is now reading it?
			 *
			 * The alternative -- last *toucher*, updating the owner on every hit as well
			 * as every write -- measures temporal access locality instead, and gives a
			 * materially different answer (54.5% vs 60.2% cross-session on the Qwen coder
			 * trace). Provenance is the right one for the design question, because it
			 * asks whether a session-aware layout policy would have anywhere useful to
			 * put the block. Stated here because the two are easy to confuse and the gap
			 * is large enough to matter. */
			if (b.owner < 0 || req.session_id < 0) {
				//The trace does not identify sessions, so locality is unknowable here.
				stats_.unattributed_hits++;
			} else if (b.owner == req.session_id) {
				stats_.same_session_hits++;
			} else {
				stats_.cross_session_hits++;
			}

			/* Stage 4. A block resident in host memory is served from there and reaches
			 * the device not at all -- this is the absorption the tier exists for, and it
			 * is why the CPU tier changes device READ traffic while leaving writes alone.
			 * The prefix hit still counts: the reuse happened, it just did not touch
			 * storage. */
			const uint64_t block_bytes = (uint64_t)b.sectors * kSectorBytes;
			if (cfg_.cpu_tier_bytes > 0 && cpuTierContains(keyAt(req, d))) {
				stats_.cpu_tier_hits++;
				cpuTierTouch(keyAt(req, d), block_bytes);   //an LRU hit is still a touch
				kvEvent(now, KvOp::GET, rid, keyAt(req, d), (uint32_t)d, b.tokens,
					(uint64_t)b.tokens * cfg_.kv_bytes_per_token, KvTier::CPU, KvTier::GPU);
			} else {
				if (cfg_.cpu_tier_bytes > 0) stats_.cpu_tier_misses++;
				kvEvent(now, KvOp::GET, rid, keyAt(req, d), (uint32_t)d, b.tokens,
					(uint64_t)b.tokens * cfg_.kv_bytes_per_token, KvTier::DISK, KvTier::GPU);
				emitBlockIo(b, keyAt(req, d), (uint32_t)d, OpType::READ,
					OpKind::RESTORE_READ, rid, req, now, out);
				stats_.block_reads_from_device++;
				//A miss served from the device is promoted, as LocalCPUBackend does.
				cpuTierTouch(keyAt(req, d), block_bytes);
				/* The dispatcher waits for it: a restore is get_blocking on the TTFT path,
				 * read on the submitting thread, not through the write executor, and at the
				 * READ cost -- a page-cache copy, five times faster than write_file. */
				now += readServiceNs(block_bytes);
			}
			//Loaded into the GPU, so vLLM's own cache holds it from here on.
			gpuTierTouch(keyAt(req, d), block_bytes, now);
			b.ever_read = true;
			b.last_access = now;
			touchRecency(keyAt(req, d), b);     //recency for LRU, independent of binning
			stats_.block_hits++;
		}
	}

	time_ns_t KvWorkload::evictLruFor(sectors_t need, time_ns_t now, std::vector<IoOp>& out)
	{
		/* Free capacity by dropping the least-recently-used resident blocks, which is what
		 * a filesystem-backed cache with an LRU policy does. Contrast ARENA_WRAP, where
		 * the log cursor overwrites by ADDRESS and the victim's hotness is irrelevant --
		 * that difference is worth 44% of the predicted reuse at the reference system's
		 * own capacity, because the shared root block appears in every request and a
		 * cursor eventually runs over it.
		 *
		 * O(log n) per eviction via resident_by_seq_. LMCache does exactly this inside
		 * submit_put_task, on the submitting thread, and unlinks each victim's file there
		 * and then -- so the caller pays for it before its put is even queued. That cost
		 * is returned so the dispatcher can charge it. */
		const uint64_t cap = deviceCapacitySectors();
		time_ns_t unlink_cost = 0;
		if (cap == 0) return unlink_cost;

		while (resident_sectors_ + need > cap) {
			if (resident_by_seq_.empty()) break;      //nothing left to reclaim
			const block_id_t victim = resident_by_seq_.begin()->second;

			auto it = blocks_.find(victim);
			Block& b = it->second;
			{
				const time_ns_t u = unlinkNs((uint64_t)b.sectors * kSectorBytes);
				unlink_cost += u;
				unlink_ns_total_ += u;
				++unlinks_;
			}
			kvEvent(now, KvOp::EVICT, 0, victim, b.depth, b.tokens,
				(uint64_t)b.sectors * kSectorBytes, KvTier::DISK, KvTier::NONE);
			if (cfg_.trim_on_evict) {
				for (const auto& e : extentsOf(b)) {
				IoOp op;
				op.time = now;
				op.lba = e.first;
				op.sectors = e.second;
				op.type = OpType::DEALLOCATE;
				op.io_id = next_io_id_++;
				op.kind = OpKind::EVICT_TRIM;
				op.block_id = victim;
				op.block_depth = b.depth;
				op.tokens_in_block = b.tokens;
				op.placement_hint = b.placement_hint;
				op.priority = 2;
				out.push_back(op);
				stats_.trims_issued++;
				}
			}
			if (cfg_.fs_model == FsModel::EXT4) {
				fsFree(b, now);                       //an unlink: back to the fs at the next commit
			} else {
				for (const auto& e : extentsOf(b)) {
					allocator_.Deallocate(e.first, e.second);
				}
			}
			setResident(victim, b, false);
			resident_sectors_ -= std::min<uint64_t>(resident_sectors_, b.sectors);
			stats_.blocks_evicted++;
			if (!b.ever_read) stats_.blocks_evicted_unread++;
			lba_to_block_.erase(b.lba);
		}
		return unlink_cost;
	}

	time_ns_t KvWorkload::unlinkNs(uint64_t bytes) const
	{
		if (cfg_.unlink_bandwidth_mbps <= 0.0) return cfg_.unlink_overhead_ns;
		return cfg_.unlink_overhead_ns
			+ (time_ns_t)((double)bytes / (cfg_.unlink_bandwidth_mbps * 1e6) * 1e9);
	}

	time_ns_t KvWorkload::readServiceNs(uint64_t bytes) const
	{
		if (cfg_.read_svc_bandwidth_mbps <= 0.0) return cfg_.read_svc_overhead_ns;
		return cfg_.read_svc_overhead_ns
			+ (time_ns_t)((double)bytes / (cfg_.read_svc_bandwidth_mbps * 1e6) * 1e9);
	}

	time_ns_t KvWorkload::serviceNs(uint64_t bytes) const
	{
		//overhead + transfer. Measured fit on this box: 215 us + bytes / 3,657 MB/s.
		const double transfer_ns =
			(double)bytes / (cfg_.svc_bandwidth_mbps * 1e6) * 1e9;
		return cfg_.svc_overhead_ns + (time_ns_t)transfer_ns;
	}

	time_ns_t KvWorkload::scheduleWrite(time_ns_t submit, uint64_t bytes)
	{
		/* FIFO over io_threads servers. A write starts when the earliest-free worker is
		 * available, never before it was submitted; it is readable when service ends. The
		 * queue delay is start - submit, and it is an OUTPUT -- the thing a supplied
		 * --write-latency-us would have had to guess. */
		auto it = std::min_element(exec_free_.begin(), exec_free_.end());
		const time_ns_t start = std::max(submit, *it);
		const time_ns_t svc = serviceNs(bytes);
		const time_ns_t done = start + svc;
		*it = done;
		q_n_++;
		q_sum_ += start - submit;
		svc_sum_ += svc;
		q_delays_.push_back(start - submit);
		return done;
	}

	KvWorkload::IssueStats KvWorkload::GetIssueStats() const
	{
		IssueStats s{};
		s.dispatch_busy_ns = dispatch_busy_;
		s.unlinks = unlinks_;
		s.unlink_ns = unlink_ns_total_;
		if (q_delays_.empty()) return s;
		std::vector<time_ns_t> d = q_delays_;
		std::sort(d.begin(), d.end());
		const size_t n = d.size();
		auto q = [&](double p) {
			return (double)d[std::min((size_t)(n * p), n - 1)] / 1e3;
		};
		s.writes = q_n_;
		s.queue_mean_us = (double)q_sum_ / (double)n / 1e3;
		s.queue_p50_us = q(0.50);
		s.queue_p90_us = q(0.90);
		s.queue_p99_us = q(0.99);
		s.queue_max_us = (double)d.back() / 1e3;
		s.service_mean_us = (double)svc_sum_ / (double)n / 1e3;
		/* Time-average busy workers: total service divided by the span over which writes
		 * were being served. On the reference this is ~3 against a pool of 32, which is
		 * utilisation and not the bound -- so reproducing it is a real check. */
		const time_ns_t last = *std::max_element(exec_free_.begin(), exec_free_.end());
		if (last > 0) s.in_flight = (double)svc_sum_ / (double)last;
		return s;
	}

	void KvWorkload::emitWrites(const TraceRequest& req, uint64_t rid, size_t from_depth,
		time_ns_t& now, std::vector<IoOp>& out)
	{
		emitWrites(req, rid, from_depth, req.hash_ids.size(), now, out);
	}

	//The chunks [from_depth, to_depth) of this request. The scheduler stores pass by pass.
	void KvWorkload::emitWrites(const TraceRequest& req, uint64_t rid, size_t from_depth,
		size_t to_depth, time_ns_t& now, std::vector<IoOp>& out)
	{
		const size_t n = req.hash_ids.size();
		for (size_t d = from_depth; d < std::min(to_depth, n); ++d) {
			//Tokens this block actually covers: the last is partial whenever
			//input_length is not a multiple of the block size, which it rarely is.
			const uint32_t before = (uint32_t)d * cfg_.block_tokens;
			const uint32_t tokens = (d + 1 == n) ? (req.input_tokens - before)
				: cfg_.block_tokens;
			const bool is_tail = (d + 1 == n) && (tokens < cfg_.block_tokens);
			putBlock(req, rid, keyAt(req, d), (uint32_t)d, tokens, is_tail,
				OpKind::PREFILL_WRITE, now, out);
		}
	}

	void KvWorkload::putBlock(const TraceRequest& req, uint64_t rid, block_id_t key,
		uint32_t depth, uint32_t tokens, bool is_tail, OpKind kind, time_ns_t& now,
		std::vector<IoOp>& out)
	{
		if (is_tail && !cfg_.save_unfull_chunk) {
			stats_.tail_blocks_skipped++;
			return;
		}

		//A block already resident but sitting behind an evicted ancestor is KEPT, not
		//rewritten: LMCache's put path returns early when the key is already stored.
		auto existing = blocks_.find(key);
		if (existing != blocks_.end() && existing->second.resident) {
			/* Two early returns in submit_put_task, and they differ. Key in dict:
			 * update_on_hit, so the block becomes MRU. Key still in put_tasks (write in
			 * flight, not yet readable): nothing is touched. Mirror both. The first-bin
			 * dedups on the Mooncake traces are the second kind. */
			if (cfg_.write_visibility == WriteVisibility::IMMEDIATE
				|| now >= existing->second.readable_at) {
				touchRecency(key, existing->second);
			}
			stats_.rewrites_skipped++;
			kvEvent(now, KvOp::PUT_SKIPPED, rid, key, depth, tokens,
				(uint64_t)tokens * cfg_.kv_bytes_per_token, KvTier::GPU, KvTier::DISK);
			gpuTierTouch(key, (uint64_t)existing->second.sectors * kSectorBytes, now);
			now += cfg_.dispatch_put_ns;   //the caller still made the ask
			return;
		}

		const uint64_t bytes = (uint64_t)tokens * cfg_.kv_bytes_per_token;
		/* Round the footprint up to the allocation granularity, not to a sector: a
		 * filesystem hands out whole blocks, and FIEMAP confirms xfs does exactly
		 * this. Rounding to 512 understated every block by 4 sectors at 16-token
		 * chunks. */
		/* NOTE ON WHAT `sectors` MEANS DOWNSTREAM. This is the ALLOCATED footprint,
		 * not the write size, and the two differ: 16 tokens x 49,536 B = 792,576 B is
		 * written, while 794,624 B is allocated. Every op the sidecar and the emitted
		 * trace carry is sized from the footprint, so byte volume runs +0.257% against
		 * the reference's write_file sizes while CHUNK counts are exact. Rounding up is
		 * right for placement -- not doing it made the reference look 48x more
		 * fragmented than it is -- and a partly filled 4 KiB block is still written
		 * whole at the device. Separating the two needs an extra sidecar field; until
		 * then, compare chunk counts, not bytes. */
		const uint32_t gran = cfg_.alloc_granularity ? cfg_.alloc_granularity
			: kSectorBytes;
		const uint64_t footprint = ((bytes + gran - 1) / gran) * (uint64_t)gran;
		sectors_t sectors = (sectors_t)(footprint / kSectorBytes);
		if (sectors == 0) {
			sectors = 1;
		}

		uint64_t cohort = 0;
		if (cfg_.write_streams > 1) {
			/* Round-robin: the pool hands each queued write to whichever worker is
			 * free, so consecutive writes land in different streams. */
			const uint32_t burst = std::max(1u, cfg_.write_stream_burst);
			cohort = (write_stream_rr_++ / burst) % cfg_.write_streams;
		}
		switch (cfg_.write_streams > 1 ? LayoutPolicy::LOG_ARENA : cfg_.layout) {
		case LayoutPolicy::SESSION_CLUSTER: cohort = (uint64_t)(req.session_id + 1); break;
		case LayoutPolicy::DEPTH_CLUSTER:   cohort = (uint64_t)depth; break;
		case LayoutPolicy::LAYER_COPLACE:   cohort = key; break;
		default: break;
		}

		/* Under LRU, make room BEFORE allocating so the victim is chosen by recency
		 * rather than by wherever the cursor happens to point. This is the order LMCache
		 * uses too: the caching layer is asked at `submit`, evicts and unlinks the
		 * victim(s) on the asking thread, and only then queues the write. */
		const time_ns_t submit = now;
		if (cfg_.eviction == EvictionPolicy::LRU) {
			now += evictLruFor(sectors, now, out);
		}

		/* How many extents this block lands in. Separate Allocate calls, so the
		 * pieces get unrelated addresses exactly as a filesystem's would -- which is
		 * the effect on the device: more operations, at more places. */
		uint32_t n_ext = 1;
		if (cfg_.frag_two_extents > 0.0 || cfg_.frag_three_extents > 0.0) {
			const double u = frag_rng_();
			if (u < cfg_.frag_three_extents) n_ext = 3;
			else if (u < cfg_.frag_three_extents + cfg_.frag_two_extents) n_ext = 2;
		}
		//Never split below the allocation grid, or a piece would be a partial block.
		const sectors_t grid = std::max<sectors_t>(1u,
			(cfg_.alloc_granularity ? cfg_.alloc_granularity : kSectorBytes) / kSectorBytes);
		while (n_ext > 1 && sectors / n_ext < grid) --n_ext;

		std::vector<BlockAllocator::Eviction> evicted;
		std::vector<std::pair<lba_t, sectors_t>> got;
		BlockAllocator::Extent ext{};
		if (cfg_.fs_model == FsModel::EXT4) {
			/* The filesystem places the file. Allocation is charged at the ask (after the
			 * unlinks), which is where the instrumented reference's FIEMAP-with-sync
			 * allocated it too, give or take the write's service time. */
			const uint32_t spb = fsSectorsPerBlock();
			const auto pieces = ext4_.AllocateFile((uint32_t)(sectors / spb), now);
			for (const auto& pc : pieces) got.emplace_back((lba_t)pc.first * spb, (sectors_t)(pc.second * spb));
			ext.start_lba = got.front().first;
			ext.placement_hint = 0;
		} else {
			sectors_t left = sectors;
			for (uint32_t i = 0; i < n_ext; ++i) {
				sectors_t want = left;
				if (i + 1 < n_ext) {
					/* Split on the allocation grid. The piece SIZE distribution is
					 * not calibrated against the observed 4.39/8.39/16.78/20.97 MB
					 * pieces -- only the extent count is measured -- so this is
					 * deliberately simple and said to be so. */
					const sectors_t units = left / grid;
					const sectors_t take_units = 1 + (sectors_t)(frag_rng_()
						* (double)(units - (n_ext - i - 1)));
					want = std::max<sectors_t>(grid, take_units * grid);
					if (want >= left) want = left - grid * (n_ext - i - 1);
				}
				const auto e = allocator_.Allocate(want, key, cohort, evicted);
				if (i == 0) ext = e;
				got.emplace_back(e.start_lba, want);
				left -= want;
			}
		}
		dropEvicted(evicted, now);
		resident_sectors_ += sectors;

		Block b;
		b.lba = ext.start_lba;
		b.sectors = sectors;
		if (got.size() > 1) b.extents = got;
		b.tokens = tokens;
		b.depth = depth;
		b.owner = req.session_id;
		b.last_access = submit;
		b.access_seq = ++access_clock_;
		/* Readable once the write lands. With write_latency 0 and no CompleteWrite()
		 * call the block never becomes readable, so an open-loop caller that asks for
		 * ON_COMPLETION without supplying a latency gets zero hits -- loud, rather
		 * than a quietly wrong number. */
		//`now` here is AFTER the unlink(s): that is when the write is actually queued.
		b.readable_at = (cfg_.write_visibility == WriteVisibility::IMMEDIATE)
			? submit
			//Stage 6: derive it, do not accept it. See Config::svc_bandwidth_mbps.
			: (queueOn()
				? scheduleWrite(now + WriteSubmitOffset(
						cfg_.layers_stored ? cfg_.layers_stored - 1 : 0), bytes)
			: (cfg_.write_latency > 0
				/* Complete only once the LAST slice has been submitted and served,
				 * which under layer-wise storage is a whole forward pass later than
				 * the first. */
				? now + WriteSubmitOffset(cfg_.layers_stored ? cfg_.layers_stored - 1 : 0)
					+ cfg_.write_latency
				: INT64_MAX));
		b.placement_hint = ext.placement_hint;
		b.resident = true;
		b.ever_read = false;

		/* A5.3 KVGEN-01.  THE GENERATION MUST SURVIVE THE RE-PUT.  `b` is a fresh Block,
		 * so assigning it would reset write_generation to 0 and the next ++ would hand the
		 * new write set the SAME generation the abandoned one is still using -- making the
		 * old set's in-flight completions indistinguishable from the new set's, which is
		 * exactly the confusion the generation exists to prevent.  Measured before this
		 * line existed: one key put four times took 431 "last write" events for 144
		 * registered writes, because superseded completions kept satisfying the live set. */
		{
			auto prev = blocks_.find(key);
			if (prev != blocks_.end()) b.write_generation = prev->second.write_generation;
		}
		blocks_[key] = b;
		//b.resident was set on the local copy, so index the stored one directly.
		resident_by_seq_[b.access_seq] = key;
		lba_to_block_[ext.start_lba] = key;
		stats_.block_writes++;
		if (is_tail) {
			stats_.tail_blocks_written++;
		}

		/* Stage 4, write side. The device write is issued REGARDLESS of the tier:
		 * StorageManager.put submits to every backend (storage_manager.py:412), so
		 * host memory does not absorb writes and cannot reduce device write volume.
		 * The block is still admitted to the tier, which is what makes the NEXT read
		 * of it free. */
		cpuTierTouch(key, (uint64_t)b.sectors * kSectorBytes);
		//Stamped at the ASK, which precedes the unlink: that is where the harness
		//records its submit event too, so the two timelines line up.
		/* A5.3 KVGEN-01.  Count what this block now owes, and claim a new generation,
		 * BEFORE the ops leave the engine -- the caller submits them after NextEvent()
		 * returns, so no completion can arrive until this is in place. */
		{
			const size_t first_op = out.size();
			emitBlockIo(b, key, depth, OpType::WRITE, kind, rid, req, submit, out);
			Block& stored = blocks_[key];
			stored.write_generation++;
			stored.writes_outstanding = 0;
			stored.write_completed_max = 0;
			stored.write_failed = false;
			for (size_t i = first_op; i < out.size(); ++i) {
				if (out[i].type != OpType::WRITE) continue;
				write_owner_[out[i].io_id] = { key, stored.write_generation };
				stored.writes_outstanding++;
			}
			/* Nothing to wait for (every write was filtered away) means the block is as
			 * readable as it will ever be; leave readable_at as putBlock computed it. */
		}
		kvEvent(submit, kind == OpKind::DECODE_WRITE ? KvOp::DECODE_PUT : KvOp::PUT, rid, key,
			depth, tokens, bytes, KvTier::GPU, KvTier::DISK);
		//vLLM computed it, so its own cache holds it too (reads only; the put still lands).
		gpuTierTouch(key, (uint64_t)b.sectors * kSectorBytes, submit);
		if (kind == OpKind::DECODE_WRITE) {
			stats_.decode_blocks_written++;
			decode_written_[key] = 1;
		}
		now += cfg_.dispatch_put_ns;
	}

	/* ---- decode: the DECODE_WRITE producer (Config::save_decode_cache) ---- */

	void KvWorkload::prepareDecode()
	{
		if (decode_prepared_) return;
		decode_prepared_ = true;
		children_.clear();
		if (!cfg_.save_decode_cache) return;
		/* For every block, the keys that follow it at the next depth and the index of EVERY
		 * request that shows each continuation. The trace's own statement of what came after
		 * a prefix, used to name the chunks decode produces.
		 *
		 * Two things were wrong here until 2026-09-09, both of them silent -- they only
		 * turned a lookahead into a synthesised key, which is counted but not compared:
		 *   - depth 0 was skipped, so the chain ROOT had no children and a request whose
		 *     decode begins in chunk 0 (input_tokens < block_tokens -- every short prompt)
		 *     synthesised its whole decode instead of naming the next turn's first chunk;
		 *   - only each continuation's FIRST occurrence was kept, so a continuation already
		 *     seen before this request was invisible to it even when a LATER request used it
		 *     again. In a multi-turn trace that is the common case: the popular prefixes are
		 *     the ones seen early.
		 * Occurrences are appended in ascending request order, which is what the lookahead
		 * binary-searches. */
		for (size_t i = 0; i < requests_.size(); ++i) {
			const TraceRequest& r = requests_[i];
			for (size_t d = 0; d < r.hash_ids.size(); ++d) {
				const block_id_t parent = d ? keyAt(r, d - 1) : kChainRoot;
				children_[parent].emplace_back(i, keyAt(r, d));
			}
		}
	}

	void KvWorkload::scheduleDecode(const TraceRequest& req, size_t req_index, uint64_t rid,
		time_ns_t dispatch)
	{
		if (!cfg_.save_decode_cache || req.output_tokens == 0) return;
		prepareDecode();
		const uint32_t B = cfg_.block_tokens;
		const uint64_t total = (uint64_t)req.input_tokens + req.output_tokens;
		/* Chunks whose END lies inside the decode: the first is the request's own partial
		 * input tail (if any), then one per B output tokens. Chunk k covers positions
		 * [kB, (k+1)B) of the whole sequence. LMCache stores only whole chunks. */
		const uint64_t first_k = (uint64_t)req.input_tokens / B;      //chunk containing the first output token
		block_id_t cur = first_k == 0 ? kChainRoot : keyAt(req, (size_t)first_k - 1);
		for (uint64_t k = first_k; (k + 1) * B <= total; ++k) {
			const uint64_t end_pos = (k + 1) * B;
			if (end_pos <= req.input_tokens) continue;                   //completed by prefill already
			const uint64_t output_done = end_pos - req.input_tokens;
			const time_ns_t t = dispatch + cfg_.decode_start_ns
				+ (time_ns_t)(output_done * (uint64_t)cfg_.tpot_ns);
			/* Name the chunk from the first LATER request whose prefix extends `cur`.
			 * Ties (several continuations) go to the earliest, as the store would be hit
			 * by whichever turn comes first. None: synthesise, written and never read.
			 * children_[cur] is in ascending request order, so the first entry past
			 * req_index IS that request -- no scan of the whole list, and no dependence
			 * on whether the continuation had been seen before. */
			block_id_t key = 0;
			bool found = false;
			auto it = children_.find(cur);
			if (it != children_.end()) {
				const auto& v = it->second;
				auto lo = std::upper_bound(v.begin(), v.end(), req_index,
					[](size_t idx, const std::pair<size_t, block_id_t>& pr) { return idx < pr.first; });
				if (lo != v.end()) { key = lo->second; found = true; }
			}
			if (!found) {
				key = chainBlock(cur, (block_id_t)(0xdec0de0000000000ULL ^ (rid << 20) ^ k));
				stats_.decode_blocks_synthesised++;
			} else {
				stats_.decode_blocks_looked_ahead++;
			}
			DecodePut dp; dp.time = t; dp.rid = rid; dp.req_index = req_index; dp.key = key; dp.depth = (uint32_t)k;
			decode_pending_.push_back(dp);
			std::push_heap(decode_pending_.begin(), decode_pending_.end(), std::greater<DecodePut>());
			cur = key;
		}
	}

	void KvWorkload::flushDecode(time_ns_t upto, std::vector<IoOp>& out)
	{
		while (!decode_pending_.empty() && decode_pending_.front().time <= upto) {
			std::pop_heap(decode_pending_.begin(), decode_pending_.end(), std::greater<DecodePut>());
			const DecodePut dp = decode_pending_.back();
			decode_pending_.pop_back();
			const TraceRequest& req = requests_[dp.req_index];
			/* The store runs on the connector's thread like any put: it waits for the
			 * dispatcher and pays the same per-put and unlink costs. */
			const time_ns_t start = std::max(dp.time, dispatch_free_);
			time_ns_t t = start;
			putBlock(req, dp.rid, dp.key, dp.depth, cfg_.block_tokens, false,
				OpKind::DECODE_WRITE, t, out);
			dispatch_free_ = t;
			dispatch_busy_ += t - start;
		}
	}

	time_ns_t KvWorkload::NextEventTime() const
	{
		return nextEventOr(0);
	}

	/* 0 is a TIME here -- the engine's clock starts at it -- so NextEventTime()'s 0 for
	 * "nothing" is ambiguous at the start of a run, and became a bug the day a send stopped
	 * emitting ops: the flow read the GPU scheduler's first pass, due at t=0, as no event
	 * and never woke the engine again (2026-09-15). This is the unambiguous question. */
	bool KvWorkload::HasPendingEvent() const
	{
		return nextEventOr(INT64_MAX) != INT64_MAX;
	}

	time_ns_t KvWorkload::nextEventOr(time_ns_t none) const
	{
		if (cfg_.max_concurrent_requests == 0) {
			const bool has_req = !Exhausted();
			const bool has_dec = !decode_pending_.empty();
			if (!has_req && !has_dec) return none;
			if (!has_dec) return NextArrival();
			if (!has_req) return decode_pending_.front().time;
			return std::min(NextArrival(), decode_pending_.front().time);
		}
		/* Under admission control a fourth thing can be next: a resident request
		 * finishing, which frees the slot the next arrival is waiting for. */
		const bool can_admit = !Exhausted() && SlotFree();
		time_ns_t t = INT64_MAX;
		if (can_admit) {
			t = std::min(t, cfg_.saturate_admission ? now_
				: std::max(NextArrival(), now_));
		}
		if (!decode_pending_.empty()) t = std::min(t, decode_pending_.front().time);
		if (!finish_.empty()) t = std::min(t, NextFinish());
		if (cfg_.gpu_sched) {
			/* A fifth: the GPU scheduler's next forward pass. -1 from it means it cannot
			 * run at all until the DEVICE completes a restore, and that is reported here
			 * as no event rather than as a time -- a caller must then wait. Returning a
			 * time we do not have is how an open loop gets built by accident. */
			const time_ns_t s = sched_.NextEventTime();
			if (s >= 0) t = std::min(t, std::max(s, now_));
		}
		return t == INT64_MAX ? none : t;
	}

	bool KvWorkload::NextEvent(std::vector<IoOp>& ops_out)
	{
		/* The unbounded path is kept LITERALLY as it was, not folded into the concurrent
		 * one, because it is the validated default: every emitted stream in this project
		 * comes out of these five lines, and a tie broken the other way would move ops. */
		if (cfg_.max_concurrent_requests == 0) {
			if (Exhausted() && decode_pending_.empty()) return false;
			if (!decode_pending_.empty() && (Exhausted() || decode_pending_.front().time < NextArrival())) {
				flushDecode(decode_pending_.front().time, ops_out);
				return true;
			}
			return NextRequest(NextArrival(), ops_out);
		}

		if (cfg_.gpu_sched) return nextEventScheduled(ops_out);

		if (Exhausted() && decode_pending_.empty() && finish_.empty()) return false;
		const bool can_admit = !Exhausted() && SlotFree();
		const time_ns_t arr = can_admit
			? (cfg_.saturate_admission ? now_ : std::max(NextArrival(), now_))
			: INT64_MAX;
		const time_ns_t dec = decode_pending_.empty() ? INT64_MAX : decode_pending_.front().time;
		const time_ns_t fin = finish_.empty() ? INT64_MAX : NextFinish();
		/* Every slot is busy waiting on a restore the caller has not reported yet: there is
		 * nothing this engine can do by itself, and acting on an INT64_MAX "arrival" would
		 * replay the next request at the end of time.  The wake-up comes from CompleteRead. */
		if (fin == INT64_MAX && dec == INT64_MAX && arr == INT64_MAX) return false;
		if (fin <= dec && fin <= arr) {
			now_ = std::max(now_, fin);
			return finishRequest(ops_out);
		}
		if (dec <= arr) {
			now_ = std::max(now_, dec);
			flushDecode(dec, ops_out);
			return true;
		}
		now_ = std::max(now_, arr);
		return NextRequest(arr, ops_out);
	}

	/* Hand a freshly SENT request to the GPU scheduler.
	 *
	 * The scheduler's clock and the engine's are ONE clock -- it is synced forward to the
	 * send time first, so the TTFT it reports is measured from the moment the driver would
	 * have sent this request, in the engine's own time base.
	 *
	 * Nothing about the cache is decided here. vLLM asks LMCache what a request reuses when
	 * it SCHEDULES it (get_num_new_matched_tokens, at the head of the waiting queue), not
	 * when it arrives, and loads it inside that same step; so the lookup, the reads and the
	 * stores all wait for the scheduler to ask -- lookupForScheduler(), loadForScheduler(),
	 * storeForScheduler(). Until 2026-09-15 all three happened here, at send: a request
	 * queued for seconds at batch 16 was looked up against a cache seconds too young, and
	 * its restores were charged as a private delay while every other resident request kept
	 * stepping. */
	void KvWorkload::sendToScheduler(uint64_t rid, InFlightRequest& r)
	{
		sched_.SyncClock(std::max(now_, r.admitted));
		GpuSchedRequest q;
		q.id = rid;
		q.input_tokens = r.input_tokens;
		/* Decode STEPS, not output tokens: the first token comes out of prefill, so a request
		 * that emits N tokens runs N-1 decode passes. This line ran one pass too many until
		 * 2026-09-15 -- 64 steps per request against the reference's 63 -- and it was not a
		 * rounding choice, it was a units error. */
		q.decode_steps = r.out_tokens ? (uint64_t)r.out_tokens - 1 : 0;
		q.lookup_known = false;
		sched_.Send(q);
	}

	/* LOOKUP: the pass being composed reaches this request for the first time. What the
	 * caching layer holds for it is decided NOW, at the pass's time -- the same instant
	 * vLLM's scheduler asks the connector -- so a request that waited in the queue sees
	 * every chunk that landed while it waited. */
	void KvWorkload::lookupForScheduler(uint64_t rid, time_ns_t t, std::vector<IoOp>& out)
	{
		auto f = in_flight_.find(rid);
		if (f == in_flight_.end()) return;
		InFlightRequest& r = f->second;
		const TraceRequest& req = requests_[r.index];
		applyRetention(t, out);
		//Reuse is a LOOKUP, not a model: the prefix hashes give the hit depth exactly.
		const size_t hit_depth = resolveHitDepth(req, t);
		/* vLLM asks the connector on EVERY scheduling attempt -- a request blocked at the
		 * head of the waiting queue by a full KV cache is looked up each pass until it gets
		 * in, and a preempted one is looked up again on its way back. The reuse the load
		 * acts on is the LATEST answer; the reuse the statistics count is the FIRST, which
		 * is the per-request quantity the reference's log is read for. */
		if (!r.looked_up) {
			kvEvent(t, KvOp::LOOKUP, rid, hit_depth ? keyAt(req, hit_depth - 1) : 0, (uint32_t)hit_depth,
				(uint32_t)std::min<uint64_t>((uint64_t)hit_depth * cfg_.block_tokens, req.input_tokens),
				(uint64_t)req.input_tokens * cfg_.kv_bytes_per_token, KvTier::NONE, KvTier::GPU);
			stats_.block_refs += req.hash_ids.size();
			stats_.input_tokens += req.input_tokens;
			stats_.hit_tokens += std::min<uint64_t>(
				(uint64_t)hit_depth * cfg_.block_tokens, req.input_tokens);
			r.written_depth = hit_depth;
		}
		r.hit_depth = hit_depth;
		r.looked_up = true;
		r.computed_tokens = req.input_tokens
			- std::min<uint64_t>((uint64_t)hit_depth * cfg_.block_tokens, req.input_tokens);
		sched_.SetLookup(rid, r.computed_tokens, hit_depth > 0);
	}

	/* LOAD: the connector's loop has reached this request inside the pass -- issue its
	 * restore reads at that moment. The pass cannot close until the device has landed them
	 * (closed loop, CompleteRead) or the engine's own read model says it would have (open
	 * loop), and then not before the copy into the GPU on top of that. */
	void KvWorkload::loadForScheduler(uint64_t rid, time_ns_t at, std::vector<IoOp>& out)
	{
		auto f = in_flight_.find(rid);
		if (f == in_flight_.end()) return;
		InFlightRequest& r = f->second;
		const TraceRequest& req = requests_[r.index];
		time_ns_t t = at;
		const size_t reads_begin = out.size();
		if (r.hit_depth > 0) emitRestoreReads(req, rid, r.hit_depth, t, out);
		r.reads_done = at;
		r.reads_outstanding = 0;
		r.restored_chunks = 0;
		block_id_t last_chunk = 0;
		bool seen_chunk = false;
		for (size_t i = reads_begin; i < out.size(); ++i) {
			if (out[i].type != OpType::READ) continue;
			r.reads_outstanding++;
			read_owner_[out[i].io_id] = rid;
			/* DISTINCT chunks, for the connector cost the GPU scheduler charges.
			 * max_sectors_per_io splits one chunk into several commands and the ops of one
			 * chunk are emitted consecutively, so comparing with the previous block id is
			 * enough and costs no set. */
			if (!seen_chunk || out[i].block_id != last_chunk) {
				r.restored_chunks++;
				last_chunk = out[i].block_id;
				seen_chunk = true;
			}
			if (out[i].time > r.reads_done) r.reads_done = out[i].time;
		}
		/* The dispatcher's clock after get_blocking on each read: the engine's own answer
		 * for when the restores are in hand. */
		if (t > r.reads_done) r.reads_done = t;
		sched_.SetLoadIssued(rid, r.restored_chunks);
		/* Without a closed-loop caller the engine answers for the device, from the stage-6
		 * read time it just charged these ops. With one, only CompleteRead() answers and
		 * this pass stays open until the drive says otherwise -- EXCEPT when the request
		 * issued no device reads at all (a GPU-tier hit, or a chunk the device has already
		 * dropped), in which case there is nothing to wait for and nobody who would ever
		 * call CompleteRead for it. */
		if (!cfg_.closed_loop_reads || r.reads_outstanding == 0) {
			sched_.SetReady(rid, r.reads_done);
		}
	}

	/* STORE: the pass just ran, and every chunk it finished computing is put. LMCache's
	 * connector saves at the end of each step the full chunks computed so far
	 * (wait_for_save; save_unfull_chunk decides the tail), so a 12k-token prompt's chunks
	 * become visible pass by pass over its prefill rather than all at once at its send. */
	void KvWorkload::storeForScheduler(std::vector<IoOp>& out)
	{
		for (const PrefillProgress& pr : sched_.TakePrefillProgress()) {
			auto f = in_flight_.find(pr.id);
			if (f == in_flight_.end()) continue;
			InFlightRequest& r = f->second;
			const TraceRequest& req = requests_[r.index];
			const size_t n = req.hash_ids.size();
			const size_t full = (size_t)(pr.prefilled_tokens / cfg_.block_tokens);
			const size_t to_depth = pr.finished ? n : std::min(full, n);
			if (to_depth <= r.written_depth) continue;
			const time_ns_t start = std::max(sched_.Now(), dispatch_free_);
			time_ns_t t = start;
			emitWrites(req, pr.id, r.written_depth, to_depth, t, out);
			r.written_depth = to_depth;
			dispatch_free_ = t;
			dispatch_busy_ += t - start;
		}
	}

	/* Run the GPU scheduler until it does something that takes time, answering what it
	 * asks on the way: the reuse of a request it is about to schedule, and the reads of a
	 * request it is loading. PIPELINE and DRAINED move no clock, so looping over them here
	 * keeps them out of the engine's event list.
	 *
	 * Returns false only when nothing happened AND nothing can until the device completes
	 * a restore. If this call issued reads and THEN blocked on them, it returns true, so a
	 * caller that drops the ops of a false return -- the flow does -- still submits them;
	 * otherwise the pass waits for reads nobody ever sent. */
	bool KvWorkload::stepScheduler(std::vector<IoOp>& ops_out)
	{
		const size_t emitted_before = ops_out.size();
		bool blocked = false;
		for (int i = 0; i < 65536; ++i) {
			const SchedStep s = sched_.StepOnce();
			if (s == SchedStep::LOOKUP) { lookupForScheduler(sched_.PendingId(), sched_.Now(), ops_out); continue; }
			if (s == SchedStep::LOAD) { loadForScheduler(sched_.PendingId(), sched_.PendingAt(), ops_out); continue; }
			if (s == SchedStep::BLOCKED) { blocked = true; break; }
			if (s == SchedStep::DONE) break;
			if (s == SchedStep::RAN_PASS) { storeForScheduler(ops_out); break; }
			//PIPELINE, DRAINED: no time passed; go round again.
		}
		now_ = std::max(now_, sched_.Now());
		for (uint64_t rid : sched_.TakeFinished()) {
			in_flight_.erase(rid);
		}
		return !blocked || ops_out.size() > emitted_before;
	}

	/* The event loop under Config::gpu_sched. Kept separate from the scalar-residency one
	 * above, which is the validated path and is not touched.
	 *
	 * ADMISSION WINS TIES, and that is not a detail. add_sched_model.py refills the
	 * driver's window at the top of every iteration, BEFORE it schedules a pass, so a slot
	 * freed by the previous pass is occupied again in the same instant. An engine that
	 * stepped the scheduler first on a tie would leave that slot idle for one pass and
	 * quietly offer less load than the model it is a port of. */
	bool KvWorkload::nextEventScheduled(std::vector<IoOp>& ops_out)
	{
		if (Exhausted() && decode_pending_.empty() && sched_.Idle()) return false;

		const bool can_admit = !Exhausted() && SlotFree();
		const time_ns_t arr = can_admit
			? (cfg_.saturate_admission ? now_ : std::max(NextArrival(), now_))
			: INT64_MAX;
		const time_ns_t dec = decode_pending_.empty() ? INT64_MAX : decode_pending_.front().time;
		const time_ns_t raw = sched_.NextEventTime();
		const time_ns_t sch = raw >= 0 ? std::max(raw, now_) : INT64_MAX;

		/* Each branch is guarded by whether its event EXISTS, not only by whether its
		 * time is smallest. With all three absent every time is INT64_MAX and `arr <= dec
		 * && arr <= sch` is true, so an unguarded first branch admits a request the slot
		 * limit had already refused -- which is exactly what it did: width 1 admitted the
		 * whole 12,031-request trace at once and the scheduler never ran. */
		if (can_admit && arr <= dec && arr <= sch) {
			now_ = std::max(now_, arr);
			return NextRequest(arr, ops_out);
		}
		if (dec != INT64_MAX && dec <= sch) {
			now_ = std::max(now_, dec);
			flushDecode(dec, ops_out);
			return true;
		}
		if (sch != INT64_MAX) return stepScheduler(ops_out);
		/* Nothing the engine can do: every resident request is waiting on a restore the
		 * device has not completed. The caller must let the simulator run and come back
		 * through CompleteRead(). */
		return false;
	}

	void KvWorkload::scheduleFinish(uint64_t rid, InFlightRequest& r)
	{
		/* How long the slot is held after the reads land: prefill of what must actually be
		 * computed, then one step per output token. Both terms are class D -- see
		 * Config::max_concurrent_requests. With both zero a request frees its slot the
		 * moment its reads complete, which is a declared lower bound on residency, not a
		 * claim about the stack. */
		time_ns_t hold = cfg_.prefill_fixed_ns;
		if (cfg_.prefill_tokens_per_s > 0.0) {
			hold += (time_ns_t)((double)r.computed_tokens
				/ cfg_.prefill_tokens_per_s * 1e9);
		}
		hold += (time_ns_t)r.out_tokens * cfg_.tpot_ns;
		r.finish_at = r.reads_done + hold;
		finish_.insert({ r.finish_at, rid });
	}

	bool KvWorkload::finishRequest(std::vector<IoOp>& ops_out)
	{
		(void)ops_out;   //decode puts are scheduled at admission and flushed at their own time
		auto it = finish_.begin();
		const uint64_t rid = it->second;
		finish_.erase(it);
		/* A5.3 KVGEN-11.  A slot is never freed while the request still owes a restore the
		 * caller is answering for.  Entries are not made in that state, so this is a
		 * backstop: withdraw it and let the last CompleteRead re-make it. */
		auto f = in_flight_.find(rid);
		if (f != in_flight_.end() && cfg_.closed_loop_reads && f->second.reads_outstanding > 0) {
			return true;
		}
		in_flight_.erase(rid);
		return true;
	}

	void KvWorkload::CompleteRead(uint64_t io_id, time_ns_t when, bool success)
	{
		if (cfg_.max_concurrent_requests == 0) return;
		auto o = read_owner_.find(io_id);
		if (o == read_owner_.end()) {
			//Duplicate, or a read this engine never issued. Counted, never absorbed.
			complete_read_missed_++;
			return;
		}
		const uint64_t rid = o->second;
		read_owner_.erase(o);
		auto f = in_flight_.find(rid);
		if (f == in_flight_.end()) {
			/* The request has already been finalized.  Its state is gone, so there is
			 * nothing to touch -- which is the point: a late callback must not reach it. */
			complete_read_missed_++;
			return;
		}
		InFlightRequest& r = f->second;
		if (!success) {
			/* The restore did not deliver its data.  Recorded rather than counted as a
			 * success; the slot is still released when the count drains, because holding it
			 * for ever would stall the whole run on one failure. */
			r.reads_failed = true;
			complete_read_failed_++;
		}
		if (when > r.reads_done) r.reads_done = when;
		if (r.reads_outstanding) r.reads_outstanding--;
		if (cfg_.gpu_sched) {
			/* The GPU scheduler cannot begin this request's prefill until EVERY read it
			 * issued has landed, so it is told once, at the last one. Telling it earlier
			 * would let prefill start on a partial restore. */
			if (r.reads_outstanding == 0) sched_.SetReady(rid, r.reads_done);
			return;
		}
		/* Re-time the finish on every completion: the slot is held until the SLOWEST read
		 * lands, and a caller may complete them out of order.  Under a closed loop the
		 * request is not finishable at all until the last one is in, so any entry left from
		 * the open-loop estimate is withdrawn here and re-made when the count reaches zero. */
		finish_.erase({ r.finish_at, rid });
		if (!cfg_.closed_loop_reads || r.reads_outstanding == 0) {
			scheduleFinish(rid, r);
		}
	}

	time_ns_t KvWorkload::MaxLatenessNs() const
	{
		/* Ops leave NextEvent() stamped no earlier than the event's own time minus the
		 * forward-pass stagger. A NextRequest() caller that never steps by event gets
		 * decode puts flushed at the next arrival instead, so it may see them up to one
		 * inter-arrival gap late and must sort. */
		return WriteSubmitOffset(ModelLayers() ? ModelLayers() - 1 : 0);
	}

	void KvWorkload::applyRetention(time_ns_t now, std::vector<IoOp>& out)
	{
		if (cfg_.retention_window <= 0) {
			return;
		}
		for (auto& kv : blocks_) {
			Block& b = kv.second;
			if (!b.resident || (now - b.last_access) <= cfg_.retention_window) {
				continue;
			}
			setResident(kv.first, b, false);
			stats_.blocks_evicted++;
			kvEvent(now, KvOp::EVICT, 0, kv.first, b.depth, b.tokens,
				(uint64_t)b.sectors * kSectorBytes, KvTier::DISK, KvTier::NONE);
			if (!b.ever_read) {
				stats_.blocks_evicted_unread++;
			}
			if (cfg_.fs_model == FsModel::EXT4) fsFree(b, now);
			else allocator_.Deallocate(b.lba, b.sectors);
			lba_to_block_.erase(b.lba);

			if (cfg_.trim_on_evict) {
				/* Tell the device the space is dead so garbage collection stops
				 * preserving it. Whether the consumer can actually issue a deallocate is
				 * its own concern; the generator states the intent either way, so a
				 * consumer that cannot issue it reports a visible shortfall. */
				IoOp op;
				op.time = now;
				op.lba = b.lba;
				op.sectors = b.sectors;
				op.type = OpType::DEALLOCATE;
				op.io_id = next_io_id_++;
				op.kind = OpKind::EVICT_TRIM;
				op.block_id = kv.first;
				op.block_depth = b.depth;
				op.session_id = b.owner;
				op.tokens_in_block = b.tokens;
				op.placement_hint = b.placement_hint;
				/* Housekeeping, like the capacity-eviction path at the top of this file.
				 * This was left unset, so it defaulted to 0 -- the same rank as
				 * RESTORE_READ, which blocks the forward pass -- and the emitter's
				 * min-heap then let a trim outrank a read that inference was waiting on
				 * whenever they shared a timestamp. */
				op.priority = 2;
				out.push_back(op);
				stats_.trims_issued++;
			}
		}
	}

	std::vector<KvWorkload::Resident> KvWorkload::ResidentSet() const
	{
		std::vector<Resident> out;
		out.reserve(blocks_.size());
		for (const auto& kv : blocks_) {
			const Block& b = kv.second;
			if (!b.resident) continue;
			out.push_back({ kv.first, b.lba, b.sectors, b.depth, b.tokens,
				b.last_access, b.access_seq, b.ever_read, b.placement_hint });
		}
		std::sort(out.begin(), out.end(), [](const Resident& x, const Resident& y) {
			return x.access_seq < y.access_seq;
		});
		return out;
	}

	uint64_t KvWorkload::WritesOutstandingBlocks() const
	{
		uint64_t n = 0;
		for (const auto& kv : blocks_) if (kv.second.writes_outstanding > 0) n++;
		return n;
	}

	void KvWorkload::CompleteHostWrite(uint64_t io_id, time_ns_t when, bool success)
	{
		if (cfg_.write_visibility == WriteVisibility::IMMEDIATE) {
			return;                 //already readable; nothing to report
		}
		auto o = write_owner_.find(io_id);
		if (o == write_owner_.end()) {
			/* Either a duplicate -- the id was consumed by the first report -- or a write
			 * this engine never emitted.  Both are caller errors, and both are counted
			 * rather than silently absorbed. */
			complete_write_missed_++;
			return;
		}
		const block_id_t id = o->second.first;
		const uint64_t generation = o->second.second;
		write_owner_.erase(o);

		auto it = blocks_.find(id);
		if (it == blocks_.end()) {
			complete_write_missed_++;
			return;                 //evicted before its write landed
		}
		Block& b = it->second;
		if (b.write_generation != generation) {
			/* The block was re-put while this write was in flight.  Its completion says
			 * nothing about the set now outstanding, so it must not decrement it. */
			complete_write_stale_++;
			return;
		}
		complete_write_applied_++;
		if (!success) {
			/* An unsuccessful write did not land.  The block must not become readable on
			 * the strength of the ones that did, so the whole generation is poisoned; a
			 * later re-put starts a new generation and can recover. */
			b.write_failed = true;
			complete_write_failed_++;
		}
		if (when > b.write_completed_max) b.write_completed_max = when;
		if (b.writes_outstanding > 0) b.writes_outstanding--;
		if (b.writes_outstanding != 0 || b.write_failed) {
			return;                 //not whole yet, or never will be
		}
		//THE LAST WRITE OF THE GENERATION. Readable from when it landed, not the first.
		if (b.readable_at == INT64_MAX) complete_write_first_++;
		b.readable_at = b.write_completed_max;
	}

	/* LEGACY, per-BLOCK form, kept for callers that report one completion per block rather
	 * than one per write (the generator library's own suites do).  It means "every write of
	 * this block has landed", so it clears the outstanding count outright.  The simulator
	 * uses CompleteHostWrite above, which is the exact contract. */
	void KvWorkload::CompleteWrite(block_id_t id, time_ns_t when)
	{
		if (cfg_.write_visibility == WriteVisibility::IMMEDIATE) {
			return;                 //already readable; nothing to report
		}
		auto it = blocks_.find(id);
		if (it == blocks_.end()) {
			complete_write_missed_++;
			return;                 //evicted before its write landed
		}
		complete_write_applied_++;
		if (it->second.readable_at == INT64_MAX) complete_write_first_++;
		//Earliest completion wins: a block split across operations is readable once the
		//last one lands, and a caller reporting per-operation completions would otherwise
		//keep pushing the time out.
		it->second.writes_outstanding = 0;
		it->second.write_failed = false;
		if (it->second.readable_at > when) {
			it->second.readable_at = when;
		}
	}

	bool KvWorkload::NextRequest(time_ns_t now, std::vector<IoOp>& ops_out)
	{
		if (Exhausted()) {
			return false;
		}
		const TraceRequest& req = requests_[next_request_];
		const uint64_t rid = (uint64_t)next_request_;
		next_request_++;

		/* Stage 6, the dispatcher. The caching layer serves one request's asks at a time,
		 * so this request is looked up when the previous one's dispatch has finished or at
		 * its own arrival, whichever is later, plus the per-request cost. With every
		 * dispatch cost zero `t` is `now` throughout and the engine behaves exactly as it
		 * did before the dispatcher existed. See Config::dispatch_put_ns. */
		/* Decode puts that fell due before this arrival land first, in their own order:
		 * they were queued by the connector while this request was still in flight. */
		flushDecode(now, ops_out);

		const time_ns_t start = std::max(now, dispatch_free_);
		time_ns_t t = start + cfg_.dispatch_request_ns;

		if (cfg_.gpu_sched && cfg_.max_concurrent_requests != 0) {
			/* Under the GPU scheduler a SEND touches nothing in the cache: the lookup, the
			 * restores and the stores happen in the passes that schedule this request, when
			 * vLLM would do them (sendToScheduler). The request holds its slot from here. */
			InFlightRequest r;
			r.admitted = t;
			r.reads_done = t;
			r.index = next_request_ - 1;
			r.out_tokens = req.output_tokens;
			r.input_tokens = req.input_tokens;
			auto ins = in_flight_.emplace(rid, r);
			sendToScheduler(rid, ins.first->second);
			dispatch_free_ = t;
			dispatch_busy_ += t - start;
			scheduleDecode(req, next_request_ - 1, rid, t);
			stats_.requests_replayed++;
			return true;
		}

		applyRetention(t, ops_out);

		//Reuse is a LOOKUP, not a model: the prefix hashes give the hit depth exactly.
		const size_t hit_depth = resolveHitDepth(req, t);
		kvEvent(t, KvOp::LOOKUP, rid, hit_depth ? keyAt(req, hit_depth - 1) : 0, (uint32_t)hit_depth,
			(uint32_t)std::min<uint64_t>((uint64_t)hit_depth * cfg_.block_tokens, req.input_tokens),
			(uint64_t)req.input_tokens * cfg_.kv_bytes_per_token, KvTier::NONE, KvTier::GPU);
		stats_.block_refs += req.hash_ids.size();
		/* Token-weighted reuse, for comparison against a serving stack's own hit-token
		 * count. The hit prefix is contiguous, so it covers hit_depth whole blocks --
		 * capped at input_length, since the final block of a request is usually partial. */
		stats_.input_tokens += req.input_tokens;
		stats_.hit_tokens += std::min<uint64_t>(
			(uint64_t)hit_depth * cfg_.block_tokens, req.input_tokens);

		const size_t reads_begin = ops_out.size();
		if (hit_depth > 0) {
			emitRestoreReads(req, rid, hit_depth, t, ops_out);
		}
		/* Admission control: this request now holds a slot, and holds it until every
		 * restore read it just issued has completed and its prefill and decode are done.
		 * The reads are counted here rather than derived from hit_depth because
		 * max_io_sectors splits one chunk into several device commands, and it is the
		 * COMMANDS the device completes. */
		if (cfg_.max_concurrent_requests != 0) {
			InFlightRequest r;
			r.admitted = t;
			r.reads_done = t;
			r.index = next_request_ - 1;
			r.out_tokens = req.output_tokens;
			r.computed_tokens = req.input_tokens
				- std::min<uint64_t>((uint64_t)hit_depth * cfg_.block_tokens,
					req.input_tokens);
			r.input_tokens = req.input_tokens;
			block_id_t last_chunk = 0;
			bool seen_chunk = false;
			for (size_t i = reads_begin; i < ops_out.size(); ++i) {
				if (ops_out[i].type != OpType::READ) continue;
				r.reads_outstanding++;
				read_owner_[ops_out[i].io_id] = rid;
				/* DISTINCT chunks, for the connector cost the GPU scheduler charges.
				 * max_sectors_per_io splits one chunk into several commands and the ops
				 * of one chunk are emitted consecutively, so comparing with the previous
				 * block id is enough and costs no set. */
				if (!seen_chunk || ops_out[i].block_id != last_chunk) {
					r.restored_chunks++;
					last_chunk = ops_out[i].block_id;
					seen_chunk = true;
				}
				/* No closed-loop caller? Then the engine completes the read itself at the
				 * time its own stage-6 read model already charged, so residency is still
				 * defined and an open-loop concurrent run is meaningful. A caller that
				 * does call CompleteRead() overrides this with the device's answer. */
				if (ops_out[i].time > r.reads_done) r.reads_done = ops_out[i].time;
			}
			auto ins = in_flight_.emplace(rid, r);
			/* A5.3 KVGEN-11.  The slot is held until the reads LAND, so the finish is not
			 * scheduled while any is outstanding and a caller is answering for them.
			 * scheduleFinish used to run here unconditionally with reads_done set to the
			 * engine's own estimate, so the finish could fire -- and free the slot -- before
			 * the device completed anything: measured, the next request issued its reads
			 * 335,804 ns before the previous request's were done, and concurrency 1 behaved
			 * exactly like concurrency 8.  With no closed-loop caller the engine still
			 * answers for the device from its stage-6 read time, which is the open-loop
			 * contract its own suite pins. */
			if (!cfg_.closed_loop_reads || ins.first->second.reads_outstanding == 0) {
				scheduleFinish(rid, ins.first->second);
			}
		}
		emitWrites(req, rid, hit_depth, t, ops_out);
		dispatch_free_ = t;
		dispatch_busy_ += t - start;
		//Decode begins once the prefill has been dispatched; its puts arrive later.
		scheduleDecode(req, next_request_ - 1, rid, t);

		stats_.requests_replayed++;
		return true;
	}
}
