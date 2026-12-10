#ifndef KVGEN_MOE_WORKLOAD_H
#define KVGEN_MOE_WORKLOAD_H

#include <cstddef>
#include <map>
#include <string>
#include <vector>
#include "kvgen/io_op.h"
#include "kvgen/moe/expert_cache.h"
#include "kvgen/moe/geometry.h"
#include "kvgen/moe/placement.h"
#include "kvgen/moe/trace.h"

namespace kvgen { namespace moe
{
	/* THE ENGINE: a routing trace in, storage operations out.
	 *
	 * Same contract as the KV engine, deliberately: the CALLER owns the clock, so a closed
	 * loop can push time forward when storage is slow and the engine's schedule follows.
	 *
	 *     w.Configure(cfg, &placement);
	 *     w.LoadTrace(steps);
	 *     while (!w.Exhausted()) w.NextStep(now, ops);
	 *
	 * WHAT ONE STEP DOES. For each MoE layer in order, the router's chosen experts are
	 * resolved against the GPU tier, then the host tier, then the device. A demand that
	 * reaches the device becomes reads, split twice -- at the loader's transfer size and
	 * again at the device's command ceiling -- and its deadline is THAT LAYER'S start,
	 * because layer l+1 cannot run until layer l's experts are in GPU memory. */
	enum class TierComposition
	{
		/* Every demand references BOTH tiers, so the host holds a superset of the GPU.
		 * Gated identity: SSD loads == the reuse curve's misses at the HOST capacity,
		 * whatever the GPU above it does. */
		INCLUSIVE_ON_DEMAND,
		/* The host sees only what the GPU misses, and takes the GPU's victims at its own
		 * most-recent end. Gated identity: an LRU pair composed this way behaves as ONE
		 * LRU of gpu + host capacity, so SSD loads == the curve's misses at the SUM. */
		EXCLUSIVE_WITH_DEMOTION
	};

	const char* ToString(TierComposition c);
	bool ParseTierComposition(const std::string& s, TierComposition& out);

	enum class ExpertEventKind { DEMAND, EVICT, STAGE };
	enum class Tier { GPU, HOST, DISK, NONE };
	const char* ToString(ExpertEventKind k);
	const char* ToString(Tier t);

	/* The LOGICAL stream, before addresses exist -- the MoE counterpart of the KV side's
	 * kvops.csv. The engine's counters and this stream are asserted equal in the tests, so
	 * a tier analysis and a comparison table cannot drift apart. */
	struct ExpertEvent
	{
		time_ns_t time{ 0 };
		step_id_t step{ 0 };
		layer_id_t layer{ 0 };
		expert_id_t expert{ 0 };
		ExpertEventKind kind{ ExpertEventKind::DEMAND };
		Tier tier{ Tier::NONE };   //DEMAND: which tier served it. EVICT: which tier dropped it.
	};

	class MoeWorkload
	{
	public:
		struct Config
		{
			//---- A: the model ----
			MoeModelGeometry geom{};
			uint64_t expert_bytes{ 0 };       //derived from geom; the emitter refuses a disagreement

			//---- B: the deployed stack ----
			uint64_t gpu_cache_experts{ 0 };
			/* PER-LAYER GPU POOL. When set, `gpu_cache_experts` is the capacity of EACH MoE
			 * layer's own pool rather than of one shared cache, and there are as many pools
			 * as the model has MoE layers.
			 *
			 * This is not a modelling preference. The reference system allocates one
			 * expert-weight pair per MoE layer (vLLM's `create_weights`), so a layer's slots
			 * physically cannot hold another layer's expert. A global cache of the same
			 * total size is a DIFFERENT policy -- it can give a hot layer more slots than a
			 * cold one -- and comparing one against the other would measure the difference
			 * between two caches rather than anything about storage.
			 *
			 * It has its own gated identity: the demands reaching the device are the SUM
			 * over layers of that layer's own reuse curve at this capacity. */
			bool gpu_cache_per_layer{ false };
			uint64_t host_cache_experts{ 0 };
			CachePolicy gpu_policy{ CachePolicy::LRU };
			CachePolicy host_policy{ CachePolicy::LRU };
			TierComposition composition{ TierComposition::INCLUSIVE_ON_DEMAND };
			/* The loader's own transfer size -- the size of one pread it issues against the
			 * store. A device command ceiling applies UNDER it, so the two split
			 * independently and both have to be right. */
			uint32_t xfer_kib{ 1024 };
			sectors_t max_sectors_per_io{ 256 };
			uint32_t alloc_granularity{ 4096 };
			uint32_t io_queue_depth{ 4 };

			//---- C: measured, and ZERO until measured on this box ----
			/* kvgen's class-C constants are LMCache's, on another device, for another
			 * access shape. They are deliberately NOT inherited: a zero service model means
			 * the engine reports submission times only, and says so, rather than reporting
			 * a completion it invented. */
			double svc_overhead_us{ 0.0 };
			double svc_bandwidth_mbps{ 0.0 };
			/* Time one MoE layer's compute takes with its experts already resident. Used
			 * ONLY where the trace carries no captured cadence -- a captured layer time is
			 * class A and always wins. */
			double layer_compute_us{ 0.0 };

			//---- D: declared free ----
			/* Closed loop: a layer waits for the previous layer's fills to land, so storage
			 * delay stretches the schedule instead of being absorbed. Open loop (default)
			 * runs every step at its recorded time whatever storage did -- which is the
			 * right baseline, and is also why an open-loop slack figure is not a prediction
			 * of anything once the queue stops draining. */
			bool stall_propagates{ false };
			/* Emit the staging writes that put the store on the device in the first place.
			 * On by default because they are real device traffic -- the model load -- and
			 * leaving them out silently understates a device's lifetime writes. */
			bool stage_writes{ true };
			uint32_t warmup_steps{ 0 };
		};

		struct Stats
		{
			uint64_t steps{ 0 };
			uint64_t layer_demands{ 0 };
			uint64_t expert_demands{ 0 };
			uint64_t gpu_hits{ 0 };
			uint64_t host_hits{ 0 };
			uint64_t ssd_loads{ 0 };
			uint64_t gpu_evictions{ 0 };
			uint64_t host_evictions{ 0 };
			uint64_t staged_experts{ 0 };
			//---- after splitting: what the device sees ----
			uint64_t device_reads{ 0 };
			uint64_t device_writes{ 0 };
			uint64_t read_bytes{ 0 };
			uint64_t write_bytes{ 0 };
			/* Only meaningful when a service model is configured; 0 otherwise, and the
			 * emitter says which. */
			uint64_t deadline_misses{ 0 };
			time_ns_t max_lateness{ 0 };
			time_ns_t last_fill_landing{ 0 };
		};

		void Configure(const Config& cfg, const ExpertPlacement* placement);
		void LoadTrace(std::vector<RoutingStep> steps);
		void Reset();

		bool Exhausted() const { return next_ >= steps_.size(); }
		/* The pass NextStep() will run, without consuming it. A closed-loop consumer needs
		 * its id, phase and request set to label a per-pass latency, and has no other way to
		 * get them: a pass the pool served completely emits no ops at all. */
		const RoutingStep* PeekStep() const
		{
			return next_ < steps_.size() ? &steps_[next_] : nullptr;
		}
		time_ns_t NextStepTime() const;
		/* Runs one step at the caller's clock, appending its operations. Ops are produced
		 * in layer order, which is NOT time order once a service model staggers them, so a
		 * backend that needs a schedule sorts within MaxLatenessNs(). */
		void NextStep(time_ns_t now, std::vector<IoOp>& ops);

		/* The bound on how far out of order NextStep may emit: one step's whole layer span.
		 * A reorder buffer smaller than this lets rows escape in the wrong order. */
		time_ns_t MaxLatenessNs() const { return max_lateness_bound_; }

		const Stats& GetStats() const { return st_; }
		const std::vector<ExpertEvent>& Events() const { return events_; }
		const ExpertCache& Gpu() const { return gpu_; }
		/* The per-layer pools, empty unless gpu_cache_per_layer is set. A resident-set dump
		 * has to walk these instead of Gpu() in that mode, or it reports an empty cache. */
		const std::map<layer_id_t, ExpertCache>& GpuPerLayer() const { return gpu_per_layer_; }
		const ExpertCache& Host() const { return host_; }
		bool HasServiceModel() const { return cfg_.svc_bandwidth_mbps > 0.0 || cfg_.svc_overhead_us > 0.0; }

		/* The staging writes, emitted once before the first step. Separate from NextStep so
		 * a caller studying serving traffic can leave them out deliberately rather than by
		 * forgetting them. */
		void EmitStaging(std::vector<IoOp>& ops);

	private:
		void clearRunState();
		time_ns_t serviceOne(time_ns_t submit, uint64_t bytes);
		void splitAndEmit(std::vector<IoOp>& ops, expert_uid_t uid, time_ns_t at,
			OpKind kind, OpType type, step_id_t step, time_ns_t deadline, time_ns_t* landing);

		Config cfg_;
		const ExpertPlacement* place_{ nullptr };
		std::vector<RoutingStep> steps_;
		size_t next_{ 0 };
		ExpertCache gpu_, host_;
		std::map<layer_id_t, ExpertCache> gpu_per_layer_;
		ExpertCache& gpuFor(layer_id_t layer);
		std::vector<ExpertEvent> events_;
		std::vector<time_ns_t> server_free_;
		uint64_t io_id_{ 1 };
		time_ns_t max_lateness_bound_{ 0 };
		time_ns_t prev_step_end_{ 0 };
		bool staged_{ false };
		Stats st_;
	};
}}

#endif // !KVGEN_MOE_WORKLOAD_H
