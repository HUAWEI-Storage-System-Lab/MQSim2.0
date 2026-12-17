#include "IOFlowKvGen.h"
#include "../../sim/Engine.h"
#include <kvgen/model_geometry.h>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include <cstdio>
#include <cstdlib>

using namespace kvgen;

namespace Host_Components
{
/* AUTO only when asked for by name: a misspelt format fell through to autodetection
 * until 2026-09-15, which happens to reach the same answer on every trace here and would
 * mask the typo the day it did not. Eviction and Fs_Model refuse an unknown value; so
 * does this now. */
static TraceFormat fmtOf(const std::string& s)
{
	if (s == "MOONCAKE") return TraceFormat::MOONCAKE;
	if (s == "QWEN_BAILIAN") return TraceFormat::QWEN_BAILIAN;
	if (s == "AUTO" || s.empty()) return TraceFormat::AUTO;
	PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Trace_Format> must be AUTO, MOONCAKE or QWEN_BAILIAN")
	return TraceFormat::AUTO;
}

IOFlowKvGen::IOFlowKvGen(const sim_object_id_type& name, uint16_t flow_id,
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
	const IOFlowParameterSetKvGen& kv)
	: IOFlowBase(name, flow_id, start_lsa_on_device, end_lsa_on_device, io_queue_id,
		nvme_submission_queue_size, nvme_completion_queue_size, priority_class, 0,
		initial_occupancy_ratio, 0, SSD_device_type, pcie_root_complex, sata_hba,
		enabled_logging, logging_period, logging_file_path, fdpReclaimGroupIdentifier,
		fdpPlacementHandle, printPlaceHolder, consolePrint, host_completion_check_mode,
		host_completion_check_delay, host_request_submission_delay),
	kv_(kv)
{
}

IOFlowKvGen::~IOFlowKvGen() {}

HostIORequest* IOFlowKvGen::GenerateNextRequest() { return nullptr; }

void IOFlowKvGen::ValidateSimulationConfig() {}

void IOFlowKvGen::StartSimulation()
{
	IOFlowBase::StartSimulation();

	KvWorkload::Config c;
	c.block_tokens = kv_.Block_Tokens;
	/* Resolve the KV geometry BEFORE anything else: kv_bytes_per_token defaults to 0, and a
	 * zero there is an integer divide-by-zero deep in the engine, not a friendly error. The
	 * first build of this flow crashed with SIGFPE at startup for exactly that reason -- it
	 * carried Model through from the XML and never looked it up. */
	if (kv_.Bytes_Per_Token) {
		c.kv_bytes_per_token = kv_.Bytes_Per_Token;
	} else {
		const ModelGeometry* g = FindModel(kv_.Model);
		if (!g) PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: unknown <Model>, and no <Bytes_Per_Token>")
		c.kv_bytes_per_token = KvBytesPerToken(*g);
		c.model_layers = g->layers;
	}
	if (c.kv_bytes_per_token == 0) PRINT_ERROR("KvGen flow: kv_bytes_per_token resolved to 0")
	c.retention_window = 0;
	/* THE CACHE CAP, and the flow dropped it on the floor until 2026-09-14. <Retain_GB> was
	 * parsed into the parameter set and then never reached the engine, so retention_bytes
	 * stayed 0 -- "no cap" -- and the disk tier was bounded only by the DEVICE's address
	 * space. Every closed-loop run before this line therefore held a cache the size of the
	 * SSD and evicted almost nothing, which makes its reuse an upper bound rather than the
	 * deployment's: coder@150 reports 9,764 hits uncapped against 7,887 at the reference's
	 * own 28 GiB. The 2026-09-11 op-count gate could not see it, because it compared the
	 * flow against an ASCII arm run the same way.
	 *
	 * This is the same failure the stage-6 constants had in the first build of this flow:
	 * KvWorkload::Config defaults it to a value that means "off", and the real value lives
	 * in kvgen_emit's argument defaults rather than in the struct. */
	c.retention_bytes = (uint64_t)(kv_.Retain_GB * 1e9);
	/* And with it the policy that actually frees anything. Config::eviction defaults to
	 * ARENA_WRAP -- eviction by running out of ADDRESS SPACE -- so on a device whose range
	 * dwarfs the cache nothing is ever evicted no matter what the cap says: coder@150 wrote
	 * 33,134 chunks, exactly its distinct-block count, and reported 0 evictions.
	 *
	 * Eviction and Fs_Model were parsed by IOFlowParameterSetKvGen and then never read,
	 * exactly as Retain_GB was. Three declared parameters that did nothing is not three
	 * separate slips: a parameter set and a flow that are written apart have no way to say
	 * which fields were consumed, so the check below refuses an unknown value rather than
	 * falling back to a default that silently means "off". */
	if (!ParseEvictionPolicy(kv_.Eviction, c.eviction))
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: unknown <Eviction>")
	if (kv_.Fs_Model == "ext4") {
		c.fs_model = FsModel::EXT4;
		/* The ext4 model's own parameters are probed constants, not flow inputs: the
		 * emitter carries them as argument defaults and this takes the same ones. Only
		 * the block size follows the configured granularity. */
		c.fs_ext4.commit_interval = (time_ns_t)(5.0 * 1e9);
	} else if (kv_.Fs_Model == "none") {
		c.fs_model = FsModel::NONE;
	} else {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Fs_Model> must be ext4 or none")
	}
	c.trim_on_evict = kv_.Trim_On_Evict;
	c.alloc_granularity = kv_.Alloc_Granularity;
	c.max_sectors_per_io = kv_.Max_IO_Sectors;
	/* The engine's tier is sized in BYTES; the deployment reports it in tokens (vLLM's
	 * "GPU KV cache size: N tokens"), so convert with the geometry just resolved. */
	c.gpu_tier_bytes = (uint64_t)kv_.Gpu_Tier_Tokens * c.kv_bytes_per_token;
	c.save_decode_cache = kv_.Save_Decode_Cache;
	c.max_output_tokens = kv_.Max_Output_Tokens;
	c.force_output_tokens = kv_.Force_Output_Tokens;
	c.tpot_ns = (time_ns_t)(kv_.Tpot_ms * 1e6);
	c.decode_start_ns = (time_ns_t)(kv_.Decode_Start_ms * 1e6);
	c.max_concurrent_requests = kv_.Max_Concurrent_Requests;
	c.saturate_admission = kv_.Saturate_Admission;
	c.prefill_fixed_ns = (time_ns_t)(kv_.Prefill_Fixed_ms * 1e6);
	c.prefill_tokens_per_s = kv_.Prefill_Tok_Per_s;
	/* THE CLOSED LOOP, and it is a configuration not a code path: leave the stage-6 write
	 * queue out of it so the DEVICE is the queue. write_latency 0 with ON_COMPLETION leaves
	 * readable_at at INT64_MAX until CompleteWrite(). Using both would count the device
	 * twice. The dispatcher's own costs stay on -- those are LMCache's, not the drive's. */
	/* LMCache's costs above the device -- see IOFlowParameterSetKvGen. Without these the
	 * flow emits a request's whole write set at one instant. */
	c.dispatch_put_ns = (time_ns_t)(kv_.Dispatch_Put_us * 1000.0);
	c.unlink_overhead_ns = (time_ns_t)(kv_.Unlink_Overhead_us * 1000.0);
	c.unlink_bandwidth_mbps = kv_.Unlink_mbps;
	c.read_svc_overhead_ns = (time_ns_t)(kv_.Read_Svc_Overhead_us * 1000.0);
	c.read_svc_bandwidth_mbps = kv_.Read_Svc_Bandwidth_mbps;
	/* In the closed loop the READ SERVICE MODEL IS OFF, as the write queue below is. The
	 * engine's stage-6 read term -- 38.4 us of allocate/bookkeeping plus a page-cache copy
	 * at 18,566 MB/s -- stands in for the storage read when no device is present. Here the
	 * device IS present, and the connector constant (2,144.1 us/chunk = to_gpu 2,103.1 +
	 * the disk tier's 41 us of non-read overhead) already carries the bookkeeping. Left on,
	 * the term floored every request's reads_done at 165.5 us per chunk regardless of what
	 * the device did: the audit of 2026-09-15 found load_ms/chunk at exactly 2.3096 on all
	 * three traces, the device's own time invisible beneath it, and ~7% of every load
	 * charged twice. */
	if (kv_.Gpu_Sched) {
		c.read_svc_overhead_ns = 0;
		c.read_svc_bandwidth_mbps = 0.0;
		/* And the STORE side: the dispatcher's per-put and unlink costs do not delay a
		 * store's visibility here either. In the serving stack they are paid INSIDE the
		 * step -- wait_for_save() runs on the engine thread after the forward
		 * (kv_connector_model_runner_mixin.py:99) and LMCache's store() submits each put,
		 * unlink included, on that thread -- so by the time the pass ends and the token is
		 * out, every put of the pass is already queued to the executor, and a chunk becomes
		 * readable when the device has written it. Stamping the puts through the
		 * dispatcher chain AFTER the pass, as the emitter does for the harness's separate
		 * dispatcher thread, made them visible up to 50 ms too late on a full prefill pass
		 * and cost traceA@16 3% of its reuse (3,080 chunks against 3,181 measured; 3,173 with
		 * the stores at pass end). The per-put submit cost is inside the prefill rate the
		 * step model uses (the 4,780 tok/s probe ran with LMCache storing); the UNLINK is
		 * not -- the probe evicted nothing -- and is therefore NOT CHARGED anywhere in the
		 * closed loop: ~0.18 ms per evicting put on the engine thread, ~20 ms on a full
		 * prefill pass against a full cache, about 5% of such a pass. Open; class C once
		 * measured in the vLLM path. */
		c.dispatch_put_ns = 0;
		c.unlink_overhead_ns = 0;
		c.unlink_bandwidth_mbps = 0.0;
	}
	c.io_threads = kv_.IO_Threads;
	c.write_visibility = kv_.Immediate_Visibility ? WriteVisibility::IMMEDIATE
		: WriteVisibility::ON_COMPLETION;
	c.write_latency = 0;
	c.svc_bandwidth_mbps = 0.0;
	/* THE OTHER HALF OF THE CLOSED LOOP. Write visibility alone puts the device on the
	 * REUSE path: a chunk is not readable until the drive says it landed. The scheduler
	 * puts it on the LATENCY path as well -- a request cannot begin prefilling until
	 * every restore read it issued has completed, so a slow drive delays its first token,
	 * delays the forward passes behind it, and delays the admission of whatever was
	 * queued behind that. closed_loop_reads says only CompleteRead() may answer, so a
	 * flow that stopped calling it would STALL rather than quietly fall back to the
	 * engine's analytic read time and report an open-loop number under this heading. */
	c.gpu_sched = kv_.Gpu_Sched;
	/* A5.3 KVGEN-11.  THIS FLOW ALWAYS ANSWERS FOR THE DEVICE: nvmeConsumeIoRequest reports
	 * every read through CompleteRead, in both scalar and scheduler mode.  The flag was tied
	 * to Gpu_Sched, so in scalar mode the engine still believed nobody was answering and
	 * finished requests on its own analytic read time -- freeing the concurrency slot while
	 * the device had the reads.  It is unconditional here because the condition it names is
	 * unconditionally true of this flow.  The open-loop default (nobody reporting) is
	 * untouched and remains what the generator library's own suite exercises. */
	c.closed_loop_reads = true;
	c.sched.token_budget = kv_.Sched_Token_Budget;
	c.sched.gpu_kv_tokens = kv_.Gpu_KV_Tokens;
	c.sched.pipeline_steps = kv_.Sched_Pipeline_Steps;
	c.sched.block_tokens = kv_.Sched_Block_Tokens;
	c.sched.decode_base_ms = kv_.Decode_Base_ms;
	c.sched.decode_ms_per_1k = kv_.Decode_ms_Per_1k;
	c.sched.prefill_tokens_per_s = kv_.Sched_Prefill_Tok_Per_s;
	c.sched.connector_ms_per_chunk = kv_.Connector_ms_Per_Chunk;

	/* The flow's OWN range, so a fold is impossible by construction -- unlike the ASCII
	 * path, where IOFlowTraceBased.cpp:86-93 silently folds any LBA past the end. */
	/* The generator reports a bad trace or a mismatched geometry by throwing, and
	 * MQSim's main() has no handler, so an uncaught std::runtime_error here takes
	 * the process down with `libc++abi: terminating due to uncaught exception` and
	 * SIGABRT - exit 134, no MQSim diagnostic, and nothing to say which flow or
	 * which parameter was at fault.  Measured: a Block_Tokens that disagrees with
	 * the trace did exactly that.
	 *
	 * Converted here to the same controlled failure every other invalid
	 * configuration in this flow produces.  Deliberately narrow: this is the
	 * boundary where a configuration error becomes a simulator error, not a general
	 * exception framework. */
	/* A5.4-5 provenance.  Only when the unit was stated explicitly, so a legacy
	 * configuration produces byte-identical output to before this existed. */
	if (!kv_.Trace_Time_Unit.empty()) {
		PRINT_MESSAGE("KvGen flow " << ID() << ": trace timestamps are "
			<< kv_.Trace_Time_Unit << "; effective Time_Scale " << kv_.Time_Scale
			<< " (trace unit -> seconds)")
	}
	try {
		w_.Configure(c, 0, (lba_t)(end_lsa_on_device - start_lsa_on_device));
		w_.LoadTrace(kv_.Trace, fmtOf(kv_.Trace_Format), ArrivalModel::AS_RECORDED, 4242,
			kv_.Time_Scale);
	} catch (const std::exception& error) {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen (" << ID() << "): the KV generator refused "
			"this configuration: " << error.what())
	}
	/* Under the GPU scheduler the flow keeps stepping the engine until the resident batch
	 * drains, so the engine itself must hold <Limit> or those steps admit more requests. */
	if (kv_.Gpu_Sched && kv_.Limit) w_.SetRequestLimit(kv_.Limit);

	scheduleStep(1);
}

bool IOFlowKvGen::workloadDone() const
{
	/* DISPATCHED is not DONE once the GPU scheduler owns residency. The limit and
	 * KvWorkload::Done() both speak about requests being ISSUED, and with a batch in
	 * flight the last ones have not reached a first token yet -- so stopping here ended
	 * the simulation with 3 of 150 requests never served, which the result file then
	 * reported as an absent population rather than as an error. */
	if (kv_.Gpu_Sched && !w_.SchedIdle()) return false;
	if (kv_.Limit && w_.GetStats().requests_replayed >= kv_.Limit) return true;
	return w_.Done();
}

void IOFlowKvGen::step()
{
	ops_.clear();
	/* KVGEN_DEBUG_EVERY=N prints the flow's state every N steps to stderr. Diagnostic only,
	 * off unless the variable is set; it exists because this box has no gdb and perf is
	 * paranoid-locked, and a live-locked simulator is otherwise a black box at 100% CPU. */
	static const long dbg_every = std::getenv("KVGEN_DEBUG_EVERY")
		? std::atol(std::getenv("KVGEN_DEBUG_EVERY")) : 0;
	static long dbg_n = 0;
	if (dbg_every > 0 && ++dbg_n % dbg_every == 0) {
		std::fprintf(stderr, "[kvgen step %ld] sim %.6f s  engine next %.6f s  inflight_req %u"
			"  ops_inflight %zu  submitted %llu completed %llu  replayed %llu  sched passes %llu"
			" admitted %llu idle %d\n", dbg_n, Simulator->Time() / 1e9,
			w_.NextEventTime() / 1e9, w_.InFlight(), inflight_.size(),
			(unsigned long long)submitted_, (unsigned long long)completed_,
			(unsigned long long)w_.GetStats().requests_replayed,
			(unsigned long long)w_.SchedPasses(), (unsigned long long)w_.SchedAdmitted(),
			(int)w_.SchedIdle());
	}
	/* Step the engine only once its next event is due on the simulator's clock. A wake-up
	 * for a held op, or one moved earlier by a completion, can come before it, and stepping
	 * then ran lookups before the device had completed the writes due earlier. scheduleStep()
	 * always registers a wake-up no later than the engine's next event. */
	if (!workloadDone() && engineDue(Simulator->Time()) && w_.NextEvent(ops_)) {
		for (const IoOp& o : ops_) pending_.emplace(o.time, o);
		generated_ops_ += ops_.size();
	} else if (workloadDone() && !decode_flushed_) {
		/* The SECOND half of the same defect, in engine state rather than in
		 * pending_. Decode puts are decided at ADMISSION (scheduleDecode) and turned
		 * into ops later, when their own time comes (flushDecode). The replay limit
		 * stops this branch from calling NextEvent, so any decode put still queued
		 * when the limit is hit was never produced at all: measured with
		 * Save_Decode_Cache=true, a request declaring 8 decode chunks alongside 8
		 * prefill blocks reported Blocks_Written 8, not 16.
		 *
		 * KvWorkload::FlushPendingDecode exists for exactly this -- "Produce every
		 * decode put still pending, in time order (end of a --limit run)" -- and had
		 * no caller anywhere in the tree. This flow is the only in-tree consumer that
		 * implements a --limit, so it is the caller the API was written for.
		 *
		 * Once, guarded: the puts are stamped at their own decode times, so they join
		 * pending_ and drain through submitDue like any other op. Unreachable with
		 * Save_Decode_Cache false, which is the default and every configuration the
		 * characterization baselines cover. */
		decode_flushed_ = true;
		w_.FlushPendingDecode(ops_);
		for (const IoOp& o : ops_) pending_.emplace(o.time, o);
		generated_ops_ += ops_.size();
	}
	submitDue(Simulator->Time());
}

/* Submit every held op whose stamped time has come, in time order. An op the engine
 * stamped in the future waits for the simulator to get there: the device must not see a
 * read before the connector would have issued it, or a write before the dispatcher
 * would have queued it -- the whole point of running the engine inside the simulator is
 * that the device's time is not hidden. */
void IOFlowKvGen::submitDue(sim_time_type now)
{
	auto it = pending_.begin();
	for (; it != pending_.end(); ++it) {
		const IoOp& o = it->second;
		if ((sim_time_type)std::max<time_ns_t>(o.time, 0) > now) break;
		if (o.type == OpType::DEALLOCATE) {
			/* The engine evicted a chunk: deallocate its extent on the device. */
			trims_requested_++;
			submitTrim(o);
			continue;
		}
		HostIORequest* r = new HostIORequest;
		r->Type = (o.type == OpType::READ) ? Host_IO_Request_Type::READ
			: Host_IO_Request_Type::WRITE;
		r->Start_LBA = start_lsa_on_device + (LHA_type)o.lba;
		r->LBA_count = o.sectors;
		r->Arrival_time = Simulator->Time();
		r->Enqueue_time = Simulator->Time();
		r->Placement_Identifier.Reclaim_Group_Identifier = fdpReclaimGroupIdentifier_;
		r->Placement_Identifier.placementHandle = fdpPlacementHandle_;
		inflight_[r] = o;
		submitted_++;
		/* The base class's generated-request counters are what IOFlowBase reports as
		 * Request_Count, IOPS and Bandwidth in the result file.  This flow submits
		 * straight to the queue pair and never goes through the base's generator, so
		 * without these they stay at zero: a run of this flow reported
		 * "total requests generated: 0 total requests serviced: 10656" while its own
		 * Device_Requests_Submitted said 10,656.  The two numbers described the same
		 * requests and only one of them was true.
		 *
		 * IOFlowKVSession hit exactly this and fixed it in 2ec676a; the KvGen adapter
		 * was developed in another repository and never received the same fix. */
		if (r->Type == Host_IO_Request_Type::READ) {
			STAT_generated_read_request_count++;
		} else {
			STAT_generated_write_request_count++;
		}
		STAT_generated_request_count++;
		submitIoRequest(r);
	}
	pending_.erase(pending_.begin(), it);
}

void IOFlowKvGen::submitTrim(const IoOp& o)
{
	/* The engine never produces a zero-length deallocate. */
	if (o.sectors == 0) return;
	const std::vector<std::pair<LHA_type, unsigned int> > extents = SplitExtents(
		start_lsa_on_device + (LHA_type)o.lba, (unsigned int)o.sectors,
		kMaxSectorsPerHostCommand);
	if (extents.size() > 1) trims_split_++;
	for (const auto& e : extents) {
		HostIORequest* r = new HostIORequest;
		r->Type = Host_IO_Request_Type::TRIM;
		r->Start_LBA = e.first;
		r->LBA_count = e.second;
		r->Arrival_time = Simulator->Time();
		r->Enqueue_time = Simulator->Time();
		r->Placement_Identifier.Reclaim_Group_Identifier = fdpReclaimGroupIdentifier_;
		r->Placement_Identifier.placementHandle = fdpPlacementHandle_;
		inflight_[r] = o;
		trims_issued_++;
		/* Counted in Request_Count, not in Read_/Write_Request_Count, as IOFlowTraceBased does. */
		STAT_generated_request_count++;
		submitIoRequest(r);
	}
}

/* The engine's next event time, clamped at 0 like an op's stamp (sim_time_type is
 * unsigned). Callers check HasPendingEvent() first. */
sim_time_type IOFlowKvGen::engineNextTime() const
{
	return (sim_time_type)std::max<time_ns_t>(w_.NextEventTime(), 0);
}

bool IOFlowKvGen::engineDue(sim_time_type now) const
{
	return w_.HasPendingEvent() && engineNextTime() <= now;
}

sim_time_type IOFlowKvGen::earliestPending() const
{
	if (pending_.empty()) return 0;
	return (sim_time_type)std::max<time_ns_t>(pending_.begin()->first, 0);
}

void IOFlowKvGen::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
{
	/* The base defers every submission by Host_Request_Submission_Delay and delivers it back
	 * as DELAYED_REQUEST_READY. Swallowing that event means nothing ever reaches the device:
	 * the first working build of this flow reported 165,670 ops submitted and 0 serviced,
	 * with the whole simulation finishing in zero time, for exactly that reason. Anything
	 * that is not our own wake-up belongs to the base. */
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
	step_scheduled_ = false;
	step_event_ = nullptr;          //the engine deletes it once this handler returns
	/* Same boundary, on the running path.  The engine can also throw mid-run - an
	 * object too large for its placement region does - and this handler is called
	 * from the simulator's event loop, so an escape would unwind through the engine
	 * and abort with a half-written result file rather than reporting anything. */
	try {
		step();
	} catch (const std::exception& error) {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen (" << ID() << "): the KV generator failed at "
			<< Simulator->Time() << " ns: " << error.what())
	}
	scheduleStep(Simulator->Time());
}

void IOFlowKvGen::scheduleStep(sim_time_type not_before)
{
	/* A step is already registered. A completion can make the engine runnable sooner (it
	 * frees a Max_Concurrent_Requests slot), so move the wake-up earlier if the engine's
	 * next event now is; never later, and never a second one. */
	if (step_scheduled_) {
		if (workloadDone() || !w_.HasPendingEvent()) return;
		const sim_time_type at = std::max<sim_time_type>(std::max(engineNextTime(), not_before),
			Simulator->Time() + 1);
		/* `at` > now, so a wake-up due now is never cancelled. IgnoreSimEvent leaves the
		 * old event queued but skipped, as FlashChip does for suspended commands. */
		if (at >= step_at_) return;
		Simulator->IgnoreSimEvent(step_event_);
		step_event_ = Simulator->RegisterSimEvent(at, this);
		step_at_ = at;
		return;
	}
	/* GENERATOR EXHAUSTION IS NOT FLOW COMPLETION, and conflating the two dropped most of
	 * every run. workloadDone() answers "will any NEW workload be generated?" -- the replay
	 * limit is reached, or KvWorkload::Done(). It says nothing about pending_, which holds
	 * ops the engine has ALREADY produced and stamped in the future.
	 *
	 * This used to read `if (step_scheduled_ || workloadDone()) return;`. Because MQSim has
	 * no per-flow "finished" signal -- Engine::StartSimulation runs until the event list is
	 * empty -- refusing to register an event IS declaring the flow finished. So the moment
	 * the generator replayed its last request the flow stopped waking itself, step() never
	 * ran again, submitDue() was never called again, and everything still held in pending_
	 * was silently discarded: measured at 86-98% of the generated operations (Stage 5E.1),
	 * 8 of 8 blocks down to 1 on the smallest fixture. The branch below that exists to wake
	 * the flow for held ops was unreachable in exactly the state that needs it.
	 *
	 * inflight_ is deliberately NOT part of this condition. Every entry in it has already
	 * been handed to IOFlowBase, so it will produce a completion, and nvmeConsumeIoRequest
	 * ends with scheduleStep(). Registering our own event for it as well is the
	 * re-registration storm step_scheduled_ was introduced to stop.
	 *
	 * decode_flushed_ is in the condition because the end-of-limit decode flush lives
	 * in step(), so the flow needs one wake-up AFTER workloadDone() turns true to run
	 * it. Without this clause a run whose last ops all fell due immediately would
	 * leave pending_ empty at this point, return, and never flush. Exactly one extra
	 * wake-up per run, not a loop: step() sets the flag unconditionally. */
	if (workloadDone() && pending_.empty() && decode_flushed_) return;
	/* The engine's own schedule decides when it runs next. Clamping forward to `now` is
	 * only for the case where its next event is already in the past -- under admission
	 * control a request may have arrived while every slot was busy. */
	const sim_time_type next = engineNextTime();
	/* No pending event means the engine has NOTHING it can do by itself. With the GPU
	 * scheduler on that is the normal state whenever a pass is waiting on a restore the
	 * device has not completed, and the only correct response is to wait: the wake-up
	 * comes from nvmeConsumeIoRequest. Registering an event anyway spins the engine at
	 * 1 ns per step for the whole length of a device read -- half a million wake-ups per
	 * read, on every read -- which is why this is a branch and not a clamp.
	 *
	 * Asked as a QUESTION, not read off `next == 0`: 0 is also the time of the first
	 * pass, and once a send stopped emitting ops that first pass was mistaken for idleness
	 * and the run ended after one simulated second with nothing scheduled. */
	if (!w_.HasPendingEvent() && pending_.empty() && w_.InFlight() > 0) return;
	sim_time_type t = std::max<sim_time_type>(next, not_before);
	/* Held ops are due at their own time, which may be earlier than the engine's next
	 * event -- and is the ONLY event while the engine waits on the device for them. */
	if (!pending_.empty()) {
		const sim_time_type due = std::max<sim_time_type>(earliestPending(), not_before);
		/* workloadDone() is in this test for the same reason as above, and leaving it
		 * out cost 602,000 wake-ups for eight commands. Once the generator is done,
		 * step() no longer calls NextEvent, so the engine's own next event is not
		 * something this flow can act on -- but HasPendingEvent() still reports one
		 * (the last admitted requests are still resident, so a finish is queued) and
		 * NextEventTime() returns it in the PAST. That collapsed `t` to `now`, and
		 * because the held op's due time is in the FUTURE the `due < t` test refused
		 * to move it forward, so the flow re-registered at now+1 once per nanosecond
		 * until the stamp arrived. With the generator done, held ops are the only
		 * thing left to act on, so their due time IS the next event. */
		if (!w_.HasPendingEvent() || workloadDone() || due < t) t = due;
	}
	const sim_time_type at = std::max<sim_time_type>(t, Simulator->Time() + 1);
	step_event_ = Simulator->RegisterSimEvent(at, this);
	step_at_ = at;
	step_scheduled_ = true;
}

void IOFlowKvGen::nvmeConsumeIoRequest(CompletionQueueEntry* cqe)
{
	/* Look the request up BEFORE the base runs: IOFlowBase::nvmeConsumeIoRequest erases it
	 * from nvme_software_request_queue and deletes it. */
	HostIORequest* req = findOutstandingRequest(cqe->Command_Identifier);
	/* findOutstandingRequest, not operator[]: an identifier that names no
	 * outstanding request would otherwise be INSERTED as a null entry here, and
	 * the base class would then find that entry and dereference it.  A nullptr
	 * simply means the completion is not one this flow is tracking; the base
	 * class makes the final judgement and diagnoses it. */
	IoOp op;
	bool ours = false;
	auto it = inflight_.find(req);
	if (it != inflight_.end()) { op = it->second; ours = true; inflight_.erase(it); }

	IOFlowBase::nvmeConsumeIoRequest(cqe);
	/* Ring the completion-queue head doorbell, exactly as IOFlowTraceBased does. Without it
	 * the device stops delivering completions once the CQ looks full: the first build of
	 * this flow serviced 127 requests of 166,225 -- one NVMe queue depth -- and then the
	 * event list simply emptied, with no error anywhere. */
	IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail();

	finishCompletion(ours, op);
}

void IOFlowKvGen::sataConsumeIoRequest(HostIORequest* request)
{
	/* SATA hands the request pointer directly -- no command-id lookup needed,
	 * unlike the NVMe path above. SATAHBA has already advanced the NCQ
	 * completion head and recycled the command identifier unconditionally
	 * before calling here, so there is no SATA equivalent of
	 * nVMeUpdateAndSubmitCompletionQueueTail to call. */
	IoOp op;
	bool ours = false;
	auto it = inflight_.find(request);
	if (it != inflight_.end()) { op = it->second; ours = true; inflight_.erase(it); }

	IOFlowBase::sataConsumeIoRequest(request);

	finishCompletion(ours, op);
}

void IOFlowKvGen::finishCompletion(bool ours, const IoOp& op)
{
	if (!ours) return;
	/* A deallocate changes nothing the engine waits on; count it apart from data ops. */
	if (op.type == OpType::DEALLOCATE) {
		trims_completed_++;
		return;
	}
	completed_++;
	const sim_time_type now = Simulator->Time();
	if (now > (sim_time_type)op.time) {
		const sim_time_type sk = now - (sim_time_type)op.time;
		sum_skew_ns_ += sk; skew_n_++;
		if (sk > max_skew_ns_) max_skew_ns_ = sk;
	}
	if (op.type == OpType::WRITE) {
		/* A5.3 KVGEN-01.  Reported per HOST WRITE, by the io_id the engine stamped, so a
		 * block spanning several writes becomes readable only when the LAST of them lands.
		 * success is always true: MQSim's device model reports no command failure (the
		 * CQE's SF_P carries a phase tag only), and inventing one here would be fiction. */
		w_.CompleteHostWrite(op.io_id, (time_ns_t)now, /*success*/ true);
	} else {
		//Holds the concurrency slot until every restore of the request has landed.
		w_.CompleteRead(op.io_id, (time_ns_t)now, /*success*/ true);
		if (op.kind == OpKind::RESTORE_READ) {
			const sim_time_type d = now - (sim_time_type)op.time;
			sum_restore_ns_ += d;
			restore_count_++;
			if (d > max_restore_ns_) max_restore_ns_ = d;
		}
	}
	/* A completion can free a concurrency slot, so the engine may now be runnable earlier
	 * than its own next arrival. scheduleStep() never queues a second step; it only moves a
	 * pending one earlier. The clock gate in step() keeps the engine behind the simulator. */
	scheduleStep(now);
}

void IOFlowKvGen::writeLatencyCsv() const
{
	if (kv_.Latency_Out.empty() || !kv_.Gpu_Sched) return;
	FILE* f = std::fopen(kv_.Latency_Out.c_str(), "w");
	if (!f) { std::fprintf(stderr, "  KvGen flow: cannot write %s\n", kv_.Latency_Out.c_str()); return; }
	/* tpot_sched_ms is the per-request MEDIAN step, the statistic the driver's itl_p50_ns
	 * records; tpot_mean_ms is the mean step, which the median hides whenever the tail is
	 * a few long passes -- and since 2026-09-15 it is: a co-resident request's load sits in
	 * the step. load_ms is this request's own load, charged to the pass that loaded it. */
	std::fprintf(f, "idx,input_tokens,computed_tokens,restored_chunks,"
		"ttft_sched_ms,tpot_sched_ms,tpot_n,tpot_mean_ms,load_ms,preemptions\n");
	for (const auto& kvp : w_.SchedRequests()) {
		const uint64_t id = kvp.first;
		const kvgen::GpuSchedRequest& q = kvp.second;
		const std::vector<double>* steps = w_.SchedStepsMs(id);
		double med = -1.0;
		if (steps && !steps->empty()) {
			std::vector<double> v = *steps;
			std::sort(v.begin(), v.end());
			med = v[v.size() / 2];       //upper median, the same convention as tpot_ms
		}
		std::fprintf(f, "%llu,%llu,%llu,%llu,", (unsigned long long)id,
			(unsigned long long)q.input_tokens, (unsigned long long)q.computed_tokens,
			(unsigned long long)q.restored_chunks);
		if (w_.SchedHasTtft(id)) std::fprintf(f, "%.3f,", w_.SchedTtftMs(id));
		else std::fprintf(f, ",");
		if (med >= 0.0) std::fprintf(f, "%.4f,", med);
		else std::fprintf(f, ",");
		std::fprintf(f, "%zu,", steps ? steps->size() : (size_t)0);
		if (steps && !steps->empty()) {
			double sum = 0.0;
			for (double x : *steps) sum += x;
			std::fprintf(f, "%.4f,", sum / (double)steps->size());
		} else std::fprintf(f, ",");
		const double load = w_.SchedLoadMs(id);
		if (load >= 0.0) std::fprintf(f, "%.4f,", load);
		else std::fprintf(f, ",");
		std::fprintf(f, "%u\n", w_.SchedPreemptionsOf(id));
	}
	std::fclose(f);
}

void IOFlowKvGen::GetStatistics(Utils::WorkloadStatistics& stats)
{
	stats.Type = Utils::Workload_Type::TRACE_BASED;
	stats.Stream_id = io_queue_id - 1;
	stats.Min_LHA = start_lsa_on_device;
	stats.Max_LHA = end_lsa_on_device;
	/* A5.5 P5-2 (A4STAT-01).  This flow's own initial_occupancy_ratio member
	 * (set correctly from the constructor's initial_occupancy_ratio parameter,
	 * which HostSystem.cpp passes from Initial_Occupancy_Percentage for every
	 * flow type uniformly) was never copied into the stats object
	 * FTL::PerformPrecondition actually reads. A configured nonzero occupancy
	 * therefore silently preconditioned nothing for KvGen: the field stayed at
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

void IOFlowKvGen::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
{
	IOFlowBase::ReportResultsInXML(name_prefix, xmlwriter);
	const auto& s = w_.GetStats();
	auto att = [&](const char* k, uint64_t v) {
		xmlwriter.WriteAttributeString(k, std::to_string(v));
	};
	att("Requests_Replayed", s.requests_replayed);
	att("Block_Refs", s.block_refs);
	att("Block_Hits", s.block_hits);
	att("Blocks_Written", s.block_writes);
	att("Blocks_Evicted", s.blocks_evicted);
	/* The drain invariant, reportable: Ops_Generated must equal
	 * Ops_Submitted + Trim_Requested + Ops_Pending_At_End, and Ops_Pending_At_End must be
	 * zero on a clean run. Asserted by tests/kv/run_tests.py. */
	att("Ops_Generated", generated_ops_);
	att("Ops_Pending_At_End", pending_.size());
	att("Ops_Submitted", submitted_);
	att("Ops_Completed", completed_);
	att("Trim_Requested", trims_requested_);
	/* Trim_Issued counts device commands; Trim_Split the trim ops longer than one command. */
	att("Trim_Issued", trims_issued_);
	/* Only when trims occurred, so a run without evictions keeps its result file. */
	if (trims_requested_ > 0) {
		att("Trim_Split", trims_split_);
		att("Trim_Completed", trims_completed_);
	}
	att("Restore_Reads_Completed", restore_count_);
	att("Avg_Restore_Latency_ns", restore_count_ ? sum_restore_ns_ / restore_count_ : 0);
	att("Max_Restore_Latency_ns", (uint64_t)max_restore_ns_);
	att("Miss_Absent", w_.MissAbsent());
	att("Miss_Deficit_Max_ns", (uint64_t)w_.MissDeficitMax());
	att("Miss_Never_Completed", w_.MissDeficitNever());
	att("Miss_Unreadable", w_.MissUnreadable());
	att("CompleteWrite_Applied", w_.CompleteWriteApplied());
	att("CompleteWrite_FirstPerBlock", w_.CompleteWriteFirst());
	att("CompleteWrite_Missed", w_.CompleteWriteMissed());
	/* A5.3 KVGEN-01 made these states reachable, so they are reported rather than left
	 * invisible: a stale completion names a write generation the block has already
	 * replaced, a failed one did not land.  Without them a block that never becomes
	 * readable looks identical to one that was simply never written. */
	att("CompleteWrite_Stale", w_.CompleteWriteStale());
	att("CompleteWrite_Failed", w_.CompleteWriteFailed());
	att("Blocks_Awaiting_Write_Completion", w_.WritesOutstandingBlocks());
	/* A5.3 KVGEN-11, the read side: the asymmetry the audit recorded -- the write path had
	 * applied/missed/first counters and the read path had none. */
	att("CompleteRead_Missed", w_.CompleteReadMissed());
	att("CompleteRead_Failed", w_.CompleteReadFailed());
	att("Requests_Awaiting_Reads_At_End", w_.RequestsAwaitingReads());
	att("Clock_Skew_Max_ns", (uint64_t)max_skew_ns_);
	att("Clock_Skew_Avg_ns", skew_n_ ? sum_skew_ns_ / skew_n_ : 0);
	if (kv_.Gpu_Sched) {
		att("Sched_Passes", w_.SchedPasses());
		att("Sched_Admitted", w_.SchedAdmitted());
		att("Sched_Preemptions", w_.SchedPreemptions());
		uint64_t with_ttft = 0;
		for (const auto& kvp : w_.SchedRequests()) if (w_.SchedHasTtft(kvp.first)) with_ttft++;
		att("Sched_Requests_With_TTFT", with_ttft);
		/* A request that never reached a first token is a request the loop LEFT BEHIND,
		 * and it must be visible rather than silently absent from the result file. */
		att("Sched_Requests_Without_TTFT", (uint64_t)w_.SchedRequests().size() - with_ttft);
		writeLatencyCsv();
	}
}
} // namespace Host_Components
