#include "IOFlowMoe.h"
#include <cinttypes>
#include "../../sim/Engine.h"
#include <kvgen/moe/trace_loader.h>
#include <kvgen/moe/geometry.h>
#include <algorithm>
#include <stdexcept>

using namespace kvgen;
using namespace kvgen::moe;

namespace Host_Components
{
IOFlowMoe::IOFlowMoe(const sim_object_id_type& name, uint16_t flow_id,
	LHA_type start_lsa_on_device, LHA_type end_lsa_on_device, uint16_t io_queue_id,
	uint16_t nvme_submission_queue_size, uint16_t nvme_completion_queue_size,
	IOFlowPriorityClass::Priority priority_class, double initial_occupancy_ratio,
	HostInterface_Types SSD_device_type,
	Communication_Components::PCIeRootComplex* pcie_root_complex, SATAHBA* sata_hba,
	bool enabled_logging, sim_time_type logging_period, std::string logging_file_path,
	uint16_t fdpReclaimGroupIdentifier, uint16_t fdpPlacementHandle,
	int printPlaceHolder, ConsolePrint* consolePrint,
	Host_Completion_Check_Mode host_completion_check_mode,
	sim_time_type host_completion_check_delay,
	sim_time_type host_request_submission_delay,
	const IOFlowParameterSetMoe& moe)
	: IOFlowBase(name, flow_id, start_lsa_on_device, end_lsa_on_device, io_queue_id,
		nvme_submission_queue_size, nvme_completion_queue_size, priority_class, 0,
		initial_occupancy_ratio, 0, SSD_device_type, pcie_root_complex, sata_hba,
		enabled_logging, logging_period, logging_file_path, fdpReclaimGroupIdentifier,
		fdpPlacementHandle, printPlaceHolder, consolePrint, host_completion_check_mode,
		host_completion_check_delay, host_request_submission_delay),
	moe_(moe)
{
}

IOFlowMoe::~IOFlowMoe()
{
	if (steps_out_) std::fclose(steps_out_);
	if (fetches_out_) std::fclose(fetches_out_);
}

HostIORequest* IOFlowMoe::GenerateNextRequest() { return nullptr; }

void IOFlowMoe::ValidateSimulationConfig()
{
	/* This was empty. It runs before StartSimulation (Engine::StartSimulation calls
	 * ValidateSimulationConfig on every object, then StartSimulation on every object), so
	 * it is where a configuration that cannot produce a meaningful run is refused before
	 * any device state exists.
	 *
	 * Deliberately NOT duplicated here: everything ExpertPlacement::Build and
	 * MoeTraceLoader::Load already refuse with a throw that StartSimulation converts to a
	 * PRINT_ERROR -- empty arena, granularity not a multiple of the sector size, STORE_ORDER
	 * without a store map, HOT_COLD with fewer than two regions, devices > 1 without a
	 * stride, an expert footprint that is not a whole number of stride units, a region that
	 * overflows the arena, and every malformed-trace shape. Re-checking those here would be
	 * two statements of the same rule that could drift apart.
	 *
	 * What is left is what only the adapter can see: values that are structurally invalid
	 * on their own, and values the adapter would otherwise silently clamp.
	 *
	 * The base's ValidateSimulationConfig is not called: SimObject declares it but no
	 * translation unit defines it, so every flow overrides it without chaining. */
	if (moe_.Trace.empty())
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Trace> is required")
	if (!kvgen::moe::FindMoeModel(moe_.Model))
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): unknown <Model> '" << moe_.Model
			<< "'")

	/* Sizes and rates. Zero is not a permissive default for any of these: it is a division
	 * or a split count that cannot be formed. */
	if (moe_.Max_IO_Sectors == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Max_IO_Sectors> must be > 0")
	if (moe_.Max_IO_Sectors > 65535)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Max_IO_Sectors> "
			<< moe_.Max_IO_Sectors << " exceeds the NVMe NLB ceiling of 65535 sectors")
	if (moe_.Alloc_Granularity == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Alloc_Granularity> must be > 0")
	if (moe_.Xfer_KiB == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Xfer_KiB> must be > 0")
	if (moe_.Layer_Compute_us < 0.0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Layer_Compute_us> is negative")
	if (moe_.Host_Per_Expert_us < 0.0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Host_Per_Expert_us> is negative")

	/* Fetch concurrency. StartSimulation reads `Max_Inflight_Experts ? ... : 1`, which
	 * silently turned a configured 0 into the reference's 1 -- a different experiment from
	 * the one asked for, reported as if it were the one asked for. Refused instead; the
	 * clamp stays as defence in depth but is now unreachable from configuration. */
	if (moe_.Max_Inflight_Experts == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Max_Inflight_Experts> must be "
			">= 1. It was silently treated as 1, which is a different experiment from the one "
			"configured.")

	/* Ssd_Count is a PLACEMENT striping factor -- 'N channel groups standing in for N SSDs
	 * behind one host', sharing the host interface, PCIe link, FTL and GC -- and NOT a count
	 * of simulated devices. It is deliberately NOT cross-checked against the simulator's
	 * device count: they are different quantities, and an earlier audit's suggestion to
	 * equate them would have rejected valid configurations. Only structural nonsense is
	 * refused here; ExpertPlacement::Build refuses the striding combinations. */
	if (moe_.Ssd_Count == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Ssd_Count> must be >= 1")
	if (moe_.Regions == 0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Regions> must be >= 1")
	if (moe_.Hot_Fraction < 0.0 || moe_.Hot_Fraction > 1.0)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Hot_Fraction> must be in [0,1]")

	/* The GPU pool. Per-layer pools are sized in experts per layer, so a pool larger than
	 * the model's expert count per layer can never be filled and silently describes a
	 * different cache than the one intended. */
	const kvgen::moe::MoeModelGeometry* g = kvgen::moe::FindMoeModel(moe_.Model);
	if (moe_.Gpu_Cache_Per_Layer && g && moe_.Gpu_Cache_Experts > g->experts_per_layer)
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Gpu_Cache_Experts> "
			<< moe_.Gpu_Cache_Experts << " exceeds the model's " << g->experts_per_layer
			<< " experts per layer, and <Gpu_Cache_Per_Layer> is true, so the pool can never "
			"be filled")

	/* String-valued policies, refused here rather than after the trace has been read. */
	kvgen::moe::PlacementPolicy pp;
	if (!kvgen::moe::ParsePlacementPolicy(moe_.Placement, pp))
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): unknown <Placement> '"
			<< moe_.Placement << "'")
	kvgen::moe::CachePolicy cp;
	if (!kvgen::moe::ParseCachePolicy(moe_.Gpu_Policy, cp))
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): unknown <Gpu_Policy> '"
			<< moe_.Gpu_Policy << "'")
	if (moe_.Fs_Model != "none" && moe_.Fs_Model != "ext4")
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): <Fs_Model> must be none or ext4")
}

void IOFlowMoe::StartSimulation()
{
	IOFlowBase::StartSimulation();

	const MoeModelGeometry* geom = FindMoeModel(moe_.Model);
	if (!geom) PRINT_ERROR("IO_Flow_Parameter_Set_Moe: unknown <Model>")
	const uint64_t expert_bytes = ExpertBytes(*geom, moe_.Alloc_Granularity);
	if (expert_bytes == 0) PRINT_ERROR("Moe flow: expert_bytes resolved to 0")

	MoeTraceLoader::Stats ts;
	std::vector<RoutingStep> steps;
	try {
		steps = MoeTraceLoader::Load(moe_.Trace, *geom, 1.0, ts, nullptr);
	} catch (const std::exception& e) {
		PRINT_ERROR(std::string("Moe flow: ") + e.what())
	}
	if (moe_.Limit && steps.size() > moe_.Limit) steps.resize(moe_.Limit);
	if (steps.empty()) PRINT_ERROR("Moe flow: the routing capture carried no steps")

	/* The MoE layer span, so a layer that missed NOTHING is still charged its compute. The
	 * engine emits ops only for misses, so the flow cannot recover the span from the ops. */
	first_layer_ = (layer_id_t)geom->dense_layers;
	last_layer_ = (layer_id_t)(geom->layers - 1);

	//---- the address map, exactly as moe_emit builds it ----
	ExpertPlacement::Config pc;
	pc.expert_bytes = expert_bytes;
	pc.alloc_granularity = moe_.Alloc_Granularity;
	pc.devices = moe_.Ssd_Count;
	pc.stride_sectors = moe_.Max_IO_Sectors;
	/* The flow's OWN range, so a fold is impossible by construction -- unlike the ASCII
	 * path, where IOFlowTraceBased.cpp:86-93 silently folds any LBA past the end and still
	 * reports a matching request count. The engine's LBAs are relative to this range and
	 * startNextFetch() adds start_lsa_on_device back on submission. */
	pc.arena_start = 0;
	pc.arena_end = (lba_t)(end_lsa_on_device - start_lsa_on_device);
	if (!ParsePlacementPolicy(moe_.Placement, pc.policy))
		PRINT_ERROR("Moe flow: unknown <Placement>")
	pc.regions = moe_.Regions;
	pc.hot_fraction = moe_.Hot_Fraction;
	/* RANDOM placement's own hardcoded default (7, see ExpertPlacement::Config) stays in
	 * force unless this flow's <Seed> was explicitly configured -- every other Placement
	 * policy ignores pc.seed entirely, so leaving it untouched here is what "no <Seed>"
	 * must mean. */
	if (moe_.Seed_Seen) pc.seed = moe_.Seed;
	if (moe_.Fs_Model == "ext4") pc.ext4 = true;
	else if (moe_.Fs_Model != "none") PRINT_ERROR("Moe flow: <Fs_Model> must be none or ext4")

	std::vector<expert_uid_t> order;
	if (!moe_.Store_Order.empty()) {
		std::FILE* f = std::fopen(moe_.Store_Order.c_str(), "r");
		if (!f) PRINT_ERROR("Moe flow: cannot open <Store_Order>")
		char line[512];
		bool first = true;
		while (std::fgets(line, sizeof line, f)) {
			if (first && (line[0] < '0' || line[0] > '9')) { first = false; continue; }
			first = false;
			unsigned l = 0, e = 0;
			if (std::sscanf(line, "%u,%u", &l, &e) == 2) order.push_back(MakeExpertUid(l, e));
		}
		std::fclose(f);
		if (order.empty()) PRINT_ERROR("Moe flow: <Store_Order> carried no rows")
	}
	try {
		place_.Build(pc, *geom, steps, order);
	} catch (const std::exception& e) {
		PRINT_ERROR(std::string("Moe flow: ") + e.what())
	}

	//---- the engine ----
	MoeWorkload::Config c;
	c.geom = *geom;
	c.expert_bytes = expert_bytes;
	c.gpu_cache_experts = moe_.Gpu_Cache_Experts;
	c.gpu_cache_per_layer = moe_.Gpu_Cache_Per_Layer;
	c.host_cache_experts = moe_.Host_Cache_Experts;
	if (!ParseCachePolicy(moe_.Gpu_Policy, c.gpu_policy))
		PRINT_ERROR("Moe flow: unknown <Gpu_Policy>")
	c.xfer_kib = moe_.Xfer_KiB;
	c.max_sectors_per_io = (sectors_t)moe_.Max_IO_Sectors;
	c.alloc_granularity = moe_.Alloc_Granularity;
	/* NO SERVICE MODEL, and that is the closed loop rather than an omission: the DEVICE is
	 * the service time. Configuring both would charge the drive twice -- the KV flow records
	 * exactly that trap. The two costs the device does NOT cover are charged by this flow
	 * between fetches, not inside the engine. */
	c.svc_overhead_us = 0.0;
	c.svc_bandwidth_mbps = 0.0;
	c.stage_writes = false;          //the store is already on the device before serving
	w_.Configure(c, &place_);
	w_.LoadTrace(steps);

	layer_compute_ns_ = (time_ns_t)(moe_.Layer_Compute_us * 1000.0);
	host_per_expert_ns_ = (time_ns_t)(moe_.Host_Per_Expert_us * 1000.0);
	lookahead_ = moe_.Lookahead_Layers;
	max_inflight_ = moe_.Max_Inflight_Experts ? moe_.Max_Inflight_Experts : 1;

	if (!moe_.Steps_Out.empty()) {
		steps_out_ = std::fopen(moe_.Steps_Out.c_str(), "w");
		if (steps_out_)
			std::fprintf(steps_out_, "step,phase,request_id,batch_tokens,"
				"start_ns,end_ns,step_ns,loads,device_ns\n");
	}
	if (!moe_.Fetches_Out.empty()) {
		fetches_out_ = std::fopen(moe_.Fetches_Out.c_str(), "w");
		if (fetches_out_)
			/* `issue` is the fetch's index in the pass's queue -- the ISSUE order, which is
			 * the routing order and is placement-independent. Rows are written at
			 * completion, so the file order is not: two experts issued at one instant
			 * complete in whichever order their devices finish, and a placement gate that
			 * compared file order called an inert map non-inert (2026-09-14). */
			std::fprintf(fetches_out_, "step,layer,expert,commands,start_ns,end_ns,device_ns,issue\n");
	}
	advance(1);
}

void IOFlowMoe::advance(sim_time_type at)
{
	/* EARLIEST WINS, and that is not a detail. The first version kept one pending wake-up and
	 * ignored any later request -- so when a completion scheduled the compute's end
	 * (T + 1.645 ms) before the slot's release (T + 0.533 ms), the release wake was DROPPED
	 * and the fetcher sat idle until the compute finished. Lookahead then did nothing at all:
	 * depth 1 measured exactly the same 229.1 ms as depth 0, because the overlap it was
	 * supposed to buy was never scheduled.
	 *
	 * Registering an extra event is harmless here: this handler only reads state -- release
	 * slots, issue what the horizon allows, compute what is due -- and the ENGINE is stepped
	 * only in IDLE, which the phase guards. That is the distinction the KV flow's
	 * step_scheduled_ rule was protecting, and it still holds.
	 *
	 * ONE EVENT PER INSTANT, though. The second version remembered a single pending wake and
	 * forgot it when that wake fired, so every wake that then asked for the same future
	 * instant -- the FETCHING branch asks for slot_frees_.front() on every wake -- registered
	 * another event there. Harmless for the simulation, ruinous for the simulator: under a
	 * DPU completing four experts out of order the pile of duplicates grew by one per
	 * completion and moved intact from slot-free to slot-free, and a cell that runs in a
	 * minute crawled at 0.5 ms of simulated time per 6 s of wall clock. The set below is the
	 * engine's queue as this flow sees it; a time already in it is already going to fire. */
	const sim_time_type t = std::max<sim_time_type>(at, Simulator->Time() + 1);
	if (!pending_wakes_.insert((time_ns_t)t).second) return;
	Simulator->RegisterSimEvent(t, this);
}

void IOFlowMoe::pullStep()
{
	queue_.clear();
	qi_ = 0;
	if (w_.Exhausted()) return;

	const sim_time_type now = Simulator->Time();
	step_start_ = now;
	step_device_ns_ = 0;
	/* Label the pass BEFORE running it. A pass the pool served completely emits no ops, so
	 * its id cannot be recovered from the op stream afterwards -- and those passes are
	 * exactly the ones a TBT series must not silently drop. */
	if (const RoutingStep* st = w_.PeekStep()) {
		step_id_ = st->step;
		step_phase_ = (int)st->phase;
		step_tokens_ = st->batch_tokens;
		step_request_ = st->request_ids.empty() ? -1 : st->request_ids.front();
	}
	/* THE CLOSED LOOP IN ONE LINE: the pass runs at the SIMULATOR's clock, not at the time
	 * the capture recorded. A device that fell behind has already pushed `now` forward, so
	 * the whole schedule stretches -- which is what the real tier does and what the ASCII
	 * replay, stamped at the reference's times, cannot express. */
	std::vector<IoOp> ops;
	/* G-01, the RUNNING half. StartSimulation already wraps MoeTraceLoader::Load and
	 * ExpertPlacement::Build, but NextStep -- which calls ExpertPlacement::Lba, and throws
	 * when an expert falls outside the arena -- was unwrapped, so a mid-run geometry or
	 * placement failure escaped through the simulator's event loop and took the process
	 * down with an uncaught std::runtime_error and SIGABRT: no MQSim diagnostic, no
	 * indication of which flow, and a half-written result file. Converted to the same
	 * controlled failure the KV flow uses, and deliberately just as narrow: this is the
	 * boundary where a generator error becomes a simulator error, not a general exception
	 * framework. */
	try {
		w_.NextStep((time_ns_t)now, ops);
	} catch (const std::exception& error) {
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): the MoE generator failed at "
			<< Simulator->Time() << " ns: " << error.what())
	}

	/* One Fetch per expert, in the engine's emission order, with that expert's commands
	 * grouped. The engine splits an expert across the device's command ceiling and stamps
	 * split_index/count, so the grouping is read off the ops rather than recomputed. */
	for (const IoOp& o : ops) {
		if (o.type != OpType::READ) continue;
		if (queue_.empty() || queue_.back().uid != (expert_uid_t)o.block_id) {
			Fetch f;
			f.layer = (layer_id_t)o.layer;
			f.uid = (expert_uid_t)o.block_id;
			queue_.push_back(f);
		}
		queue_.back().ops.push_back(o);
	}
	qi_ = 0;
	done_count_ = 0;
	inflight_fetches_ = 0;
	slot_frees_.clear();
	layer_outstanding_.clear();
	layer_installed_.clear();
	for (const Fetch& f : queue_) {
		layer_outstanding_[f.layer]++;
		commands_generated_ += f.ops.size();
	}
	fetches_generated_ += queue_.size();
	/* computed_through_ is the last layer whose compute FINISHED, so before anything runs it
	 * sits one below the first MoE layer. */
	computed_through_ = (layer_id_t)(first_layer_ - 1);
	host_free_ = (time_ns_t)Simulator->Time();
	compute_busy_until_ = (time_ns_t)Simulator->Time();
	/* A5.6 P6-5.  Captured once, on this flow's very first pass only -- see the
	 * member's declaration (IOFlowMoe.h). */
	if (first_compute_start_ns_ < 0) {
		first_compute_start_ns_ = compute_busy_until_;
	}
}

void IOFlowMoe::submitFetch(size_t i)
{
	Fetch& f = queue_[i];
	f.started = Simulator->Time();
	f.remaining = (uint32_t)f.ops.size();
	inflight_fetches_++;
	for (const IoOp& o : f.ops) {
		HostIORequest* r = new HostIORequest;
		r->Type = Host_IO_Request_Type::READ;
		r->Start_LBA = start_lsa_on_device + (LHA_type)o.lba;
		r->LBA_count = o.sectors;
		r->Arrival_time = Simulator->Time();
		r->Enqueue_time = Simulator->Time();
		r->Placement_Identifier.Reclaim_Group_Identifier = fdpReclaimGroupIdentifier_;
		r->Placement_Identifier.placementHandle = fdpPlacementHandle_;
		inflight_[r] = i;
		submitted_++;
		/* D-02. The base class's generated-request counters are what IOFlowBase reports as
		 * Request_Count, Read/Write_Request_Count, IOPS and Bandwidth. This flow submits
		 * straight to the queue pair and never goes through the base's generator, so
		 * without these they stayed at zero: a run of this flow reported
		 * "total requests generated: 0 total requests serviced: 102" while its own
		 * Device_Commands_Submitted said 102. The two numbers described the same commands
		 * and only one of them was true.
		 *
		 * Incremented once per HostIORequest, immediately before submitIoRequest, which is
		 * the contract every other flow in this tree follows (Stage 5E.2 established that
		 * all four increment per HostIORequest; the statistic's NAME is misleading but its
		 * definition is uniform, and this stage does not change it). Every MoE command is a
		 * read -- the expert store is written before the run, see Config::stage_writes --
		 * so only the read counter moves. */
		STAT_generated_read_request_count++;
		STAT_generated_request_count++;
		submitIoRequest(r);
	}
}

void IOFlowMoe::releaseSlots()
{
	const time_ns_t now = (time_ns_t)Simulator->Time();
	while (!slot_frees_.empty() && slot_frees_.front() <= now) {
		slot_frees_.pop_front();
		inflight_fetches_--;
	}
}

void IOFlowMoe::pumpFetches()
{
	/* THE LOOKAHEAD GATE. `computed_through_ + 1` is the layer about to compute, so at
	 * lookahead 0 the fetcher may work on exactly that layer -- a DEMAND-driven tier, which
	 * is the reference. At lookahead d it may run d layers past it. Fetches are issued in
	 * order, so a later layer never starts before an earlier one. */
	const layer_id_t horizon = (layer_id_t)(computed_through_ + 1 + lookahead_);
	while (qi_ < queue_.size() && inflight_fetches_ < max_inflight_
		&& queue_[qi_].layer <= horizon) {
		submitFetch(qi_);
		qi_++;
	}
}

bool IOFlowMoe::advanceCompute()
{
	/* Run every layer whose turn has come and whose experts have landed, IN SIMULATOR TIME.
	 * Layer l waits for layer l-1's compute AND for its own experts, so a fetch that lands
	 * late pushes every later layer -- that dependency is the reason this flow exists.
	 * Returns true when the whole pass has computed. */
	const time_ns_t now = (time_ns_t)Simulator->Time();
	while (computed_through_ < last_layer_) {
		const layer_id_t l = (layer_id_t)(computed_through_ + 1);
		time_ns_t start = compute_busy_until_;
		auto lo = layer_outstanding_.find(l);
		if (lo != layer_outstanding_.end()) {
			/* EVERY expert of the layer, not the first one. layer_installed_[l] is set by
			 * each arrival taking a max, so it exists as soon as ONE lands -- testing only
			 * for its presence let a layer compute with one expert of twenty in hand, ran
			 * the frontier off the end of the model while fetches were still arriving, and
			 * closed the pass 25 ms early with 8 of its reads unlogged. */
			if (lo->second != 0) return false;
			start = std::max(start, layer_installed_[l]);
		}
		const time_ns_t end = start + layer_compute_ns_;
		if (end > now) { advance((sim_time_type)end); return false; }
		compute_busy_until_ = end;
		computed_through_ = l;
		pumpFetches();                  //the horizon moved, so more fetches may be released
	}
	return true;
}

void IOFlowMoe::finishStep()
{
	const sim_time_type now = (sim_time_type)compute_busy_until_;
	steps_done_++;
	if (steps_out_) {
		static const char* PH[] = { "unknown", "prefill", "decode" };
		std::fprintf(steps_out_, "%" PRIu64 ",%s,%" PRId64 ",%u,%" PRId64 ",%" PRId64
			",%" PRId64 ",%zu,%" PRId64 "\n",
			(uint64_t)step_id_, PH[step_phase_ < 3 ? step_phase_ : 0], step_request_,
			step_tokens_, (int64_t)step_start_, (int64_t)now,
			(int64_t)(now - step_start_), queue_.size(), (int64_t)step_device_ns_);
		/* Flushed per pass: a simulator that hangs leaves a truncated file otherwise, and
		 * "no output" reads as "no progress" when it may be neither. */
		std::fflush(steps_out_);
	}
	queue_.clear();
	qi_ = 0;
	advance(now + 1);
}

void IOFlowMoe::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
{
	/* The base defers every submission by Host_Request_Submission_Delay and hands it back as
	 * DELAYED_REQUEST_READY. Swallowing that event means nothing ever reaches the device --
	 * the KV flow reported 165,670 submitted and 0 serviced for exactly this reason. */
	if (static_cast<IOFlowEventTypes>(event->Type) == IOFlowEventTypes::DELAYED_REQUEST_READY) {
		HandleDelayedSubmit(event);
		return;
	}
	/* And a completion entry the host has not looked at yet.  This flow's own
	 * wake-ups carry type 0, so a base event left unclaimed here would be taken
	 * for one of them. */
	if (static_cast<IOFlowEventTypes>(event->Type) == IOFlowEventTypes::DELAYED_COMPLETION_READY) {
		HandleDelayedCompletion(event);
		return;
	}
	const sim_time_type now = Simulator->Time();
	pending_wakes_.erase((time_ns_t)now);   //this is that wake; the instant is free again

	switch (phase_) {
	case Phase::DONE:
		return;

	case Phase::IDLE:
		/* Start the next forward pass at the SIMULATOR's clock, not the capture's. That one
		 * substitution is the closed loop: a device that fell behind has already pushed
		 * `now` forward, so the whole schedule stretches. */
		if (w_.Exhausted()) { phase_ = Phase::DONE; return; }
		pullStep();
		phase_ = Phase::FETCHING;
		advance(now + 1);
		return;

	case Phase::FETCHING:
		releaseSlots();
		pumpFetches();
		if (!advanceCompute()) {
			/* Nothing more can be issued or computed at this instant. The next thing to
			 * happen is a slot freeing or a command landing; advanceCompute() has already
			 * scheduled the compute wake if that is what we are waiting for. */
			if (!slot_frees_.empty()) advance((sim_time_type)slot_frees_.front());
			return;
		}
		completePass();
		return;
	}
}

void IOFlowMoe::completePass()
{
	/* THE PASS ENDS WHEN ITS LAST COMPUTE ENDS, and the next one starts one tick later. That
	 * used to go through a TAIL phase reached by a wake: finishStep() ran at the TAIL wake,
	 * set IDLE, and returned WITHOUT scheduling anything -- the next pass started whenever
	 * some other pending wake happened to fire. With the duplicate wakes of the old advance()
	 * that was always the very next tick, so every recorded pass began at end + 1 by luck;
	 * with one event per instant it began at end + 2 or + 3, and the step log moved by a
	 * nanosecond or two per pass (measured 2026-09-14: 1, 3, 4, ... ns cumulative). Now the
	 * pass is closed the moment advanceCompute() reports it complete, recorded at
	 * compute_busy_until_ as before, and finishStep() itself asks for end + 1. */
	finishStep();
	phase_ = Phase::IDLE;
}

void IOFlowMoe::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
{
	/* Look the request up BEFORE the base runs: IOFlowBase::nvmeConsumeIoRequest erases it
	 * from nvme_software_request_queue and deletes it. */
	HostIORequest* req = findOutstandingRequest(cqe->Command_Identifier);
	/* findOutstandingRequest, not operator[]: an identifier that names no
	 * outstanding request would otherwise be INSERTED as a null entry here, and
	 * the base class would then find that entry and dereference it.  A nullptr
	 * simply means the completion is not one this flow is tracking; the base
	 * class makes the final judgement and diagnoses it. */
	bool ours = false;
	size_t fetch_index = 0;
	auto it = inflight_.find(req);
	if (it != inflight_.end()) { ours = true; fetch_index = it->second; inflight_.erase(it); }

	IOFlowBase::nvmeConsumeIoRequest(cqe);
	/* Ring the completion-queue head doorbell, as IOFlowTraceBased does. Without it the
	 * device stops delivering completions once the CQ looks full: the KV flow serviced
	 * exactly one queue depth and then the event list emptied, with no error. */
	IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();

	finishFetchCompletion(ours, fetch_index);
}

void IOFlowMoe::sataConsumeIoRequest(HostIORequest* request)
{
	/* SATA hands the request pointer directly -- no command-id lookup needed,
	 * unlike the NVMe path above. SATAHBA has already advanced the NCQ
	 * completion head and recycled the command identifier unconditionally
	 * before calling here, so there is no SATA equivalent of
	 * nVMeUpdateAndSubmitCompletionQueueTail to call. */
	bool ours = false;
	size_t fetch_index = 0;
	auto it = inflight_.find(request);
	if (it != inflight_.end()) { ours = true; fetch_index = it->second; inflight_.erase(it); }

	IOFlowBase::sataConsumeIoRequest(request);

	finishFetchCompletion(ours, fetch_index);
}

void IOFlowMoe::finishFetchCompletion(bool ours, size_t fetch_index)
{
	if (!ours) return;

	completed_++;
	/* BOUNDS, not operator[] on trust. fetch_index was valid when the command was
	 * submitted, but queue_ is cleared by pullStep() and finishStep(), so a completion that
	 * arrived after its pass closed would index a shorter -- possibly empty -- vector and
	 * corrupt memory silently. Today that is unreachable by construction: advanceCompute()
	 * will not compute a layer while layer_outstanding_ for it is non-zero, and every fetch
	 * belongs to a layer built from this same queue, so the pass cannot close with a
	 * command still in the device. "Unreachable by construction" is exactly the claim that
	 * stops being true when someone changes the construction, and the cost of checking is
	 * one comparison per completion. */
	if (fetch_index >= queue_.size()) {
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): a completion arrived for "
			"fetch " << fetch_index << " after its forward pass had closed (queue holds "
			<< queue_.size() << "). The pass-completion condition and the outstanding-command "
			"accounting disagree.")
	}
	Fetch& f = queue_[fetch_index];
	if (--f.remaining > 0) return;                  //this expert is not whole yet

	const sim_time_type now = Simulator->Time();
	const sim_time_type d = now - f.started;
	sum_fetch_ns_ += d;
	step_device_ns_ += d;
	fetches_++;
	done_count_++;
	if (d > max_fetch_ns_) max_fetch_ns_ = d;
	if (fetches_out_) {
		std::fprintf(fetches_out_, "%" PRIu64 ",%u,%u,%zu,%" PRId64 ",%" PRId64 ",%" PRId64 ",%zu\n",
			(uint64_t)step_id_, (unsigned)UidLayer(f.uid), (unsigned)UidExpert(f.uid),
			f.ops.size(), (int64_t)f.started, (int64_t)now, (int64_t)d, fetch_index);
		std::fflush(fetches_out_);
	}
	/* INSTALL, on ONE server: the copy engine is a single path, so two experts that land
	 * together still install one after the other. The slot frees at install, not at the
	 * read's completion -- the destination buffer is busy until the copy is done. */
	const time_ns_t install = std::max<time_ns_t>((time_ns_t)now, host_free_)
		+ host_per_expert_ns_;
	host_free_ = install;
	slot_frees_.push_back(install);
	time_ns_t& li = layer_installed_[f.layer];
	if (install > li) li = install;
	/* `--layer_outstanding_[f.layer]` on a std::map would DEFAULT-CONSTRUCT a 0 entry for a
	 * layer that is not there and then decrement it, wrapping the uint32_t to 4294967295 --
	 * a layer that could never reach zero and a pass that could never close. The key is
	 * always present today, because layer_outstanding_ is built from the same queue_ these
	 * fetches came from, but the failure mode of getting it wrong is a silent hang rather
	 * than a crash, so the lookup states the requirement instead of assuming it. */
	auto lo = layer_outstanding_.find(f.layer);
	if (lo == layer_outstanding_.end() || lo->second == 0) {
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe (" << ID() << "): expert fetch for layer "
			<< (unsigned)f.layer << " completed with no outstanding count recorded for that "
			"layer. The fetch queue and the per-layer accounting disagree.")
	}
	--lo->second;
	releaseSlots();
	pumpFetches();
	if (advanceCompute() && done_count_ == queue_.size()) {
		completePass();
		return;
	}
	advance(slot_frees_.empty() ? now + 1 : (sim_time_type)slot_frees_.front());
}

sim_time_type IOFlowMoe::earliestWorkloadEventOverride() const
{
	/* A5.6 P6-5.  -1 means no pass has ever started -- an empty workload, which
	 * must fall through to the base class's own (unobserved) answer rather than
	 * claim a timestamp this flow never reached. */
	if (first_compute_start_ns_ < 0) {
		return kNoWorkloadEventOverride;
	}
	return (sim_time_type)first_compute_start_ns_;
}

sim_time_type IOFlowMoe::latestWorkloadEventOverride() const
{
	/* A5.6 P6-5.  compute_busy_until_ holds the END of the most recently
	 * finished layer's compute, reseeded to Simulator->Time() at the start of
	 * each new pass (see pullStep) and advanced forward every time a layer's
	 * compute completes (see advanceCompute) -- so at report time, after the
	 * simulation has stopped scheduling further passes, it holds the true last
	 * compute event: equal to the last fetch's completion when the final layer
	 * had nothing left to wait for, and LATER than it when the final layer's
	 * compute itself was this pass's last event. Same -1 guard as above. */
	if (first_compute_start_ns_ < 0) {
		return kNoWorkloadEventOverride;
	}
	return (sim_time_type)compute_busy_until_;
}

void IOFlowMoe::GetStatistics(Utils::WorkloadStatistics& stats)
{
	/* D-01. This was `(void)stats;`, which left HostSystem::getWorkloadsStatistics's
	 * freshly `new`-ed structure entirely unwritten and handed it to
	 * SSDDevice::PerformPreconditioning and the cache managers' DoWarmup. The struct now
	 * default-initialises every scalar, so that is no longer indeterminate; this function
	 * states the values this flow actually knows, matching what IOFlowKvGen reports for
	 * the same quantities.
	 *
	 * The flow is read-only and replays a captured routing schedule, so it is TRACE_BASED,
	 * and it declares NO generated requests and NO accessed LBAs to preconditioning: the
	 * expert store is assumed already written (Config::stage_writes is false, see
	 * StartSimulation), so there is no per-LPA access history for the Step 4 CMT
	 * warm-up to weight. (Occupancy ITSELF -- how many LPAs Step 1 preconditions --
	 * does not depend on this history since N-37: selection is uniform over the
	 * usable logical domain for every non-SYNTHETIC flow, trace-based or not.)
	 * That is a statement about this flow, not a placeholder. */
	stats.Type = Utils::Workload_Type::TRACE_BASED;
	stats.Stream_id = io_queue_id - 1;
	stats.Min_LHA = start_lsa_on_device;
	stats.Max_LHA = end_lsa_on_device;
	/* A5.5 P5-2 (A4STAT-01).  This flow's own initial_occupancy_ratio member
	 * (set correctly from the constructor's initial_occupancy_ratio parameter,
	 * which HostSystem.cpp passes from Initial_Occupancy_Percentage for every
	 * flow type uniformly) was never copied into the stats object
	 * FTL::PerformPrecondition actually reads. A configured nonzero occupancy
	 * therefore silently preconditioned nothing for MoE: the field stayed at
	 * WorkloadStatistics's own default of 0.0 regardless of configuration. */
	stats.Initial_occupancy_ratio = initial_occupancy_ratio;
	stats.Total_generated_requests = 0;
	stats.Total_accessed_lbas = 0;
	for (int i = 0; i < MAX_ARRIVAL_TIME_HISTOGRAM + 1; i++) {
		stats.Write_arrival_time.push_back(0);
		stats.Read_arrival_time.push_back(0);
	}
	for (int i = 0; i < MAX_REQSIZE_HISTOGRAM_ITEMS + 1; i++) {
		stats.Write_size_histogram.push_back(0);
		stats.Read_size_histogram.push_back(0);
	}
}

void IOFlowMoe::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
{
	/* D-02, second half. Without this the flow emitted ONLY its own nine attributes: no
	 * Request_Count, Read/Write_Request_Count, Bytes_Transferred, IOPS, Bandwidth,
	 * Device_Response_Time or End_to_End_Request_Delay appeared anywhere in the result
	 * file for a MoE run. Every other flow calls the base first. */
	IOFlowBase::ReportResultsInXML(name_prefix, xmlwriter);
	xmlwriter.WriteOpenTag(name_prefix + ".IO_Flow.Moe");
	const auto& s = w_.GetStats();
	xmlwriter.WriteAttributeString("Steps_Executed", std::to_string(steps_done_));
	xmlwriter.WriteAttributeString("Expert_Demands", std::to_string(s.expert_demands));
	xmlwriter.WriteAttributeString("GPU_Hits", std::to_string(s.gpu_hits));
	xmlwriter.WriteAttributeString("SSD_Loads", std::to_string(s.ssd_loads));
	xmlwriter.WriteAttributeString("Device_Commands_Submitted", std::to_string(submitted_));
	xmlwriter.WriteAttributeString("Device_Commands_Completed", std::to_string(completed_));
	xmlwriter.WriteAttributeString("Expert_Fetches", std::to_string(fetches_));
	/* Part 14 accounting, readable straight out of the result file. */
	xmlwriter.WriteAttributeString("Fetches_Generated", std::to_string(fetches_generated_));
	xmlwriter.WriteAttributeString("Commands_Generated", std::to_string(commands_generated_));
	/* A5.3 MoE accounting.  A logical expert fetch is not a host command: one fetch fans
	 * out into ceil(expert_bytes / xfer) commands, further split at max_sectors_per_io --
	 * 17 of them per expert on the two-layer fixture.  Commands_Pending_At_End reported
	 * queue_.size() - qi_, which is the number of UNISSUED FETCHES, under a
	 * commands-dimensioned name and inside a commands-dimensioned invariant
	 * (Commands_Generated == Device_Commands_Submitted + Commands_Pending_At_End).  The
	 * two agreed only while the value was zero.  The command count is now the real one --
	 * the commands those unissued fetches own -- and the fetch counts are reported
	 * separately under fetch names.
	 *
	 * Device_Commands_* here are this flow's own submissions, not a device-layer
	 * measurement; the common host layer supplies true physical command statistics in
	 * Phase 3, and nothing in this change invents them. */
	size_t pending_fetches = 0, pending_commands = 0;
	for (size_t i = qi_; i < queue_.size(); ++i) {
		pending_fetches++;
		pending_commands += queue_[i].ops.size();
	}
	size_t outstanding_fetches = 0;
	for (const Fetch& f : queue_) if (f.remaining > 0) outstanding_fetches++;
	xmlwriter.WriteAttributeString("Commands_Pending_At_End", std::to_string(pending_commands));
	xmlwriter.WriteAttributeString("Commands_Outstanding_At_End",
		std::to_string(inflight_.size()));
	xmlwriter.WriteAttributeString("Fetches_Pending_At_End", std::to_string(pending_fetches));
	xmlwriter.WriteAttributeString("Fetches_Outstanding_At_End",
		std::to_string(outstanding_fetches));
	/* The engine's remaining counters. The adapter reported three of sixteen; the rest are
	 * the characterization oracle a later generalization has to reproduce (Stage 5C G-09
	 * recorded them as discarded). */
	xmlwriter.WriteAttributeString("Layer_Demands", std::to_string(s.layer_demands));
	xmlwriter.WriteAttributeString("Host_Hits", std::to_string(s.host_hits));
	xmlwriter.WriteAttributeString("GPU_Evictions", std::to_string(s.gpu_evictions));
	xmlwriter.WriteAttributeString("Host_Evictions", std::to_string(s.host_evictions));
	xmlwriter.WriteAttributeString("Staged_Experts", std::to_string(s.staged_experts));
	xmlwriter.WriteAttributeString("Engine_Device_Reads", std::to_string(s.device_reads));
	xmlwriter.WriteAttributeString("Engine_Device_Writes", std::to_string(s.device_writes));
	xmlwriter.WriteAttributeString("Engine_Read_Bytes", std::to_string(s.read_bytes));
	xmlwriter.WriteAttributeString("Engine_Write_Bytes", std::to_string(s.write_bytes));
	xmlwriter.WriteAttributeString("Engine_Steps", std::to_string(s.steps));
	xmlwriter.WriteAttributeString("Mean_Fetch_ns",
		std::to_string(fetches_ ? sum_fetch_ns_ / (sim_time_type)fetches_ : 0));
	xmlwriter.WriteAttributeString("Max_Fetch_ns", std::to_string(max_fetch_ns_));
	xmlwriter.WriteCloseTag();
}
} // namespace Host_Components
