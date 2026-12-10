#include "kvgen/moe/workload.h"

#include <algorithm>
#include <stdexcept>

namespace kvgen { namespace moe
{
	const char* ToString(TierComposition c)
	{
		return c == TierComposition::INCLUSIVE_ON_DEMAND ? "INCLUSIVE_ON_DEMAND"
		                                                 : "EXCLUSIVE_WITH_DEMOTION";
	}

	bool ParseTierComposition(const std::string& s, TierComposition& out)
	{
		if (s == "INCLUSIVE_ON_DEMAND") { out = TierComposition::INCLUSIVE_ON_DEMAND; return true; }
		if (s == "EXCLUSIVE_WITH_DEMOTION") { out = TierComposition::EXCLUSIVE_WITH_DEMOTION; return true; }
		return false;
	}

	const char* ToString(ExpertEventKind k)
	{
		switch (k) {
		case ExpertEventKind::DEMAND: return "DEMAND";
		case ExpertEventKind::EVICT:  return "EVICT";
		default:                      return "STAGE";
		}
	}

	const char* ToString(Tier t)
	{
		switch (t) {
		case Tier::GPU:  return "GPU";
		case Tier::HOST: return "HOST";
		case Tier::DISK: return "DISK";
		default:         return "NONE";
		}
	}

	/* ONE function clearing the run state, called by BOTH Configure() and Reset().
	 *
	 * The KV side records this as a regression it actually shipped: Reset() cleared its own
	 * subset of the state and missed every member added later, so a reset object was not a
	 * fresh one. There is one function here for that reason, and the test asserts
	 * Reset-equals-fresh-object rather than trusting it. */
	void MoeWorkload::clearRunState()
	{
		next_ = 0;
		events_.clear();
		io_id_ = 1;
		prev_step_end_ = 0;
		staged_ = false;
		st_ = Stats{};
		server_free_.assign(std::max<uint32_t>(1, cfg_.io_queue_depth), 0);
		gpu_per_layer_.clear();
		gpu_.Configure(cfg_.gpu_cache_experts, cfg_.gpu_policy);
		host_.Configure(cfg_.host_cache_experts, cfg_.host_policy);
	}

	void MoeWorkload::Configure(const Config& cfg, const ExpertPlacement* placement)
	{
		cfg_ = cfg;
		place_ = placement;
		if (cfg_.expert_bytes == 0) throw std::runtime_error("MoeWorkload: expert_bytes is 0");
		if (cfg_.max_sectors_per_io == 0) {
			throw std::runtime_error("MoeWorkload: max_sectors_per_io is 0 -- it is a property of "
				"the target device and must be read off /sys/block, never defaulted");
		}
		/* INCLUSIVE COMPOSITION MEANS THE HOST HOLDS A SUPERSET OF THE GPU, and that is
		 * only true when the host tier is at least as large. Both tiers see the same
		 * reference string here, so each is an LRU stack over it: the GPU holds the top
		 * gpu_capacity and the host the top host_capacity. With host < gpu the GPU holds
		 * objects the host has already dropped, a host miss can be a GPU hit, and the
		 * gated identity -- SSD loads == the curve's misses at the host capacity -- stops
		 * holding.
		 *
		 * Found by the engine's own test on 2026-09-13, which is what it is for. The
		 * configuration is refused rather than allowed to run, because what it produces is
		 * not an inclusive hierarchy and reporting it as one would be a claim about the
		 * deployment that is false. A deployment really shaped that way is exclusive, and
		 * EXCLUSIVE_WITH_DEMOTION models it with its own identity. */
		if (cfg_.composition == TierComposition::INCLUSIVE_ON_DEMAND
			&& !cfg_.gpu_cache_per_layer
			&& cfg_.host_cache_experts > 0 && cfg_.host_cache_experts < cfg_.gpu_cache_experts) {
			throw std::runtime_error("MoeWorkload: INCLUSIVE_ON_DEMAND with a host tier ("
				+ std::to_string(cfg_.host_cache_experts) + " experts) smaller than the GPU tier ("
				+ std::to_string(cfg_.gpu_cache_experts) + ") is not an inclusive hierarchy: the GPU "
				"would hold objects the host has dropped. Use EXCLUSIVE_WITH_DEMOTION, which models "
				"that shape and has its own identity");
		}
		clearRunState();
	}

	void MoeWorkload::Reset() { clearRunState(); }

	/* One pool per MoE layer, created on first use so a layer the trace never touches costs
	 * nothing. Each is configured identically: the flag says the capacity is PER LAYER. */
	ExpertCache& MoeWorkload::gpuFor(layer_id_t layer)
	{
		if (!cfg_.gpu_cache_per_layer) return gpu_;
		auto it = gpu_per_layer_.find(layer);
		if (it == gpu_per_layer_.end()) {
			ExpertCache c;
			c.Configure(cfg_.gpu_cache_experts, cfg_.gpu_policy);
			it = gpu_per_layer_.emplace(layer, std::move(c)).first;
		}
		return it->second;
	}

	void MoeWorkload::LoadTrace(std::vector<RoutingStep> steps)
	{
		steps_ = std::move(steps);
		clearRunState();

		/* The reorder bound is the widest a single step's operations can spread: its last
		 * layer's time minus its first. A buffer smaller than this lets rows out in the
		 * wrong order, and the device trace stops being a schedule. */
		max_lateness_bound_ = 0;
		for (const RoutingStep& s : steps_) {
			time_ns_t lo = s.arrival, hi = s.arrival;
			for (const LayerDemand& d : s.layers) {
				if (d.layer_time < 0) continue;
				lo = std::min(lo, d.layer_time);
				hi = std::max(hi, d.layer_time);
			}
			max_lateness_bound_ = std::max(max_lateness_bound_, hi - lo);
		}
		//Where the cadence is modelled rather than captured, the span is the model's.
		const time_ns_t modelled = (time_ns_t)(cfg_.layer_compute_us * 1000.0
			* (double)MoeLayerCount(cfg_.geom));
		max_lateness_bound_ = std::max(max_lateness_bound_, modelled);
	}

	time_ns_t MoeWorkload::NextStepTime() const
	{
		return next_ < steps_.size() ? steps_[next_].arrival : 0;
	}

	/* FIFO over `io_queue_depth` servers: the earliest-free server takes the command, and
	 * the queue delay is therefore an OUTPUT rather than a supplied number. With no
	 * bandwidth and no overhead configured this returns the submission time unchanged --
	 * the engine then reports when things were ASKED for and nothing about when they
	 * landed, which is the honest state until the constants are measured on this box. */
	time_ns_t MoeWorkload::serviceOne(time_ns_t submit, uint64_t bytes)
	{
		if (!HasServiceModel()) return submit;
		auto it = std::min_element(server_free_.begin(), server_free_.end());
		const time_ns_t start = std::max(submit, *it);
		double ns = cfg_.svc_overhead_us * 1000.0;
		if (cfg_.svc_bandwidth_mbps > 0.0) ns += (double)bytes * 1000.0 / cfg_.svc_bandwidth_mbps;
		const time_ns_t finish = start + (time_ns_t)ns;
		*it = finish;
		return finish;
	}

	void MoeWorkload::splitAndEmit(std::vector<IoOp>& ops, expert_uid_t uid, time_ns_t at,
		OpKind kind, OpType type, step_id_t step, time_ns_t deadline, time_ns_t* landing)
	{
		const uint64_t footprint = AlignUp(cfg_.expert_bytes, cfg_.alloc_granularity);
		const uint64_t xfer = (uint64_t)cfg_.xfer_kib * 1024;
		const uint64_t cmd_bytes = (uint64_t)cfg_.max_sectors_per_io * kSectorBytes;

		/* THE EXTENT MAP DECIDES THE ADDRESSES, not an offset from the first one. An expert
		 * is one contiguous span under the packed map and many pieces under --fs-model ext4
		 * or a multi-device stride, and a command cannot straddle two of them -- a bio covers
		 * contiguous blocks by definition. An earlier version added the offset to Lba(uid)
		 * regardless, so the ext4 arm's placement.csv showed fragmentation that its own
		 * emitted trace did not have.
		 *
		 * THREE CUTS, and all three have to be right. The loader issues preads of its own
		 * transfer size; the block layer cuts each at the device's command ceiling; and the
		 * filesystem's extents cut both. Getting the ceiling wrong is invisible in every
		 * byte- and hit-level check and wrong by a factor in the op count -- the KV side
		 * shipped exactly that error once. */
		const std::vector<std::pair<lba_t, sectors_t>>* ex = place_->Extents(uid);
		std::vector<std::pair<lba_t, sectors_t>> whole;
		if (!ex || ex->empty()) {
			whole.emplace_back(place_->Lba(uid), (sectors_t)(footprint / kSectorBytes));
			ex = &whole;
		}
		std::vector<std::pair<lba_t, uint64_t>> pieces;   //lba, bytes
		uint64_t logical = 0;
		for (const auto& e : *ex) {
			const uint64_t ext_bytes = (uint64_t)e.second * kSectorBytes;
			uint64_t off = 0;
			while (off < ext_bytes) {
				const uint64_t xfer_left = xfer - (logical % xfer);
				uint64_t n = std::min(cmd_bytes, ext_bytes - off);
				n = std::min(n, xfer_left);
				pieces.emplace_back(e.first + off / kSectorBytes, n);
				off += n;
				logical += n;
			}
		}

		time_ns_t last = at;
		for (size_t i = 0; i < pieces.size(); ++i) {
			IoOp op;
			op.time = at;
			op.lba = pieces[i].first;
			op.sectors = (sectors_t)(pieces[i].second / kSectorBytes);
			op.type = type;
			op.io_id = io_id_++;
			op.kind = kind;
			op.block_id = uid;
			op.layer = (uint16_t)UidLayer(uid);
			op.step_id = step;
			op.split_index = (uint32_t)i;
			op.split_count = (uint32_t)pieces.size();
			op.placement_hint = place_->Hint(uid);
			op.deadline = deadline;
			/* A demand read blocks the forward pass; a staging write merely has to land
			 * eventually. Lower issues first. */
			op.priority = (type == OpType::READ) ? 0 : 2;
			last = std::max(last, serviceOne(at, pieces[i].second));
			ops.push_back(op);

			if (type == OpType::READ) { ++st_.device_reads; st_.read_bytes += pieces[i].second; }
			else { ++st_.device_writes; st_.write_bytes += pieces[i].second; }
		}
		if (landing) *landing = last;
	}

	void MoeWorkload::EmitStaging(std::vector<IoOp>& ops)
	{
		if (staged_ || !cfg_.stage_writes) { staged_ = true; return; }
		staged_ = true;
		/* The store is written ONCE, in address order, before anything is served. This is
		 * the model load, and it is real device traffic: leaving it out understates a
		 * device's lifetime writes and removes the only writes this workload ever does. */
		for (expert_uid_t uid : place_->InAddressOrder()) {
			splitAndEmit(ops, uid, 0, OpKind::EXPERT_STAGE_WRITE, OpType::WRITE, 0, -1, nullptr);
			events_.push_back(ExpertEvent{ 0, 0, UidLayer(uid), UidExpert(uid),
				ExpertEventKind::STAGE, Tier::DISK });
			++st_.staged_experts;
		}
	}

	void MoeWorkload::NextStep(time_ns_t now, std::vector<IoOp>& ops)
	{
		if (Exhausted()) return;
		if (!staged_) EmitStaging(ops);

		const RoutingStep& s = steps_[next_++];
		++st_.steps;

		/* Open loop: the step runs when the trace says, whatever storage did. Closed loop:
		 * it cannot start before the previous step's compute ended AND its fills landed --
		 * so a slow device stretches the schedule instead of the delay vanishing. */
		time_ns_t step_start = std::max(now, s.arrival);
		if (cfg_.stall_propagates) step_start = std::max(step_start, prev_step_end_);

		const time_ns_t layer_ns = (time_ns_t)(cfg_.layer_compute_us * 1000.0);
		time_ns_t layer_at = step_start;
		time_ns_t prev_layer_landing = step_start;

		for (size_t li = 0; li < s.layers.size(); ++li) {
			const LayerDemand& d = s.layers[li];
			++st_.layer_demands;

			/* A CAPTURED layer time is class A and wins outright -- it is the cadence the
			 * reference actually ran at, and it removes the compute constant from the
			 * parameter list. Under a closed loop it is a floor rather than the answer:
			 * the capture's own timing already contains the reference's stalls, so a
			 * modelled stall is added on top of it and not instead of it. */
			if (d.layer_time >= 0 && !cfg_.stall_propagates) layer_at = d.layer_time;
			else if (d.layer_time >= 0) layer_at = std::max(d.layer_time, prev_layer_landing);
			else if (li > 0) layer_at = layer_at + layer_ns;

			if (cfg_.stall_propagates) layer_at = std::max(layer_at, prev_layer_landing);

			time_ns_t layer_landing = layer_at;
			for (expert_id_t e : d.experts) {
				const expert_uid_t uid = MakeExpertUid(d.layer, e);
				++st_.expert_demands;
				std::vector<expert_uid_t> gpu_ev, host_ev;
				Tier served = Tier::DISK;

				ExpertCache& gpu = gpuFor(d.layer);
				const bool gpu_hit = gpu.Access(uid, true, &gpu_ev);
				if (gpu_hit) {
					++st_.gpu_hits;
					served = Tier::GPU;
				}

				bool host_hit = false;
				if (cfg_.composition == TierComposition::INCLUSIVE_ON_DEMAND) {
					/* EVERY demand references the host, hit or miss above it. That is what
					 * makes the tier a superset of the GPU and what makes the identity
					 * exact: the host is then an LRU over the whole reference string. */
					host_hit = host_.Access(uid, true, &host_ev);
					if (!gpu_hit && host_hit) { ++st_.host_hits; served = Tier::HOST; }
				} else if (!gpu_hit) {
					//Exclusive: the host sees only what the GPU missed, and gives it up.
					host_hit = host_.Access(uid, false, &host_ev);
					if (host_hit) { ++st_.host_hits; served = Tier::HOST; }
				}

				if (!gpu_hit && !host_hit) {
					++st_.ssd_loads;
					served = Tier::DISK;
					time_ns_t landing = layer_at;
					splitAndEmit(ops, uid, layer_at, OpKind::EXPERT_DEMAND_READ, OpType::READ,
						s.step, layer_at, &landing);
					layer_landing = std::max(layer_landing, landing);
					/* The deadline of a demand miss is the layer that asked for it, so the
					 * slack is negative by construction -- minus the service time. That is
					 * not pessimism; it is the baseline any prefetch arm is measured
					 * against, and calling it a "miss" of the deadline would be double
					 * counting, so it is only counted where a service model exists. */
					if (HasServiceModel() && landing > layer_at) {
						++st_.deadline_misses;
						st_.max_lateness = std::max(st_.max_lateness, landing - layer_at);
					}
				}

				events_.push_back(ExpertEvent{ layer_at, s.step, d.layer, e,
					ExpertEventKind::DEMAND, served });

				/* Exclusive composition: the GPU's victim goes to the host at its MOST
				 * recent end, because in the combined stack it is the (gpu_capacity + 1)-th
				 * most recent object. Getting that end wrong is what turns the pair into
				 * something that is neither one LRU nor two. */
				if (cfg_.composition == TierComposition::EXCLUSIVE_WITH_DEMOTION) {
					if (host_hit) host_.Remove(uid);       //promoted: it leaves the host
					for (expert_uid_t v : gpu_ev) host_.Insert(v, &host_ev);
				}
				for (expert_uid_t v : gpu_ev) {
					++st_.gpu_evictions;
					events_.push_back(ExpertEvent{ layer_at, s.step, UidLayer(v), UidExpert(v),
						ExpertEventKind::EVICT, Tier::GPU });
				}
				for (expert_uid_t v : host_ev) {
					++st_.host_evictions;
					events_.push_back(ExpertEvent{ layer_at, s.step, UidLayer(v), UidExpert(v),
						ExpertEventKind::EVICT, Tier::HOST });
				}
			}
			prev_layer_landing = std::max(layer_landing, layer_at + layer_ns);
			st_.last_fill_landing = std::max(st_.last_fill_landing, layer_landing);
		}
		prev_step_end_ = prev_layer_landing;
	}
}}
