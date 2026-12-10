#ifndef IOFLOWMOE_H
#define IOFLOWMOE_H

/* The MoE expert tier running INSIDE MQSim: the closed loop.
 *
 * WHY THIS EXISTS RATHER THAN AN ASCII REPLAY. moe_emit stamps every op at the time the
 * REFERENCE asked for it, so replaying that file answers "what would this device have done
 * if the workload had been offered at the reference's pace" -- which is not a prediction,
 * because a slower device would have changed the pace. Here the engine runs as a host I/O
 * flow and the device's completions decide when the next expert is asked for, so a slower
 * device stretches the schedule the way it would in the real tier.
 *
 * IT IS ALSO WHAT MAKES THE SIMULATION TRACTABLE, which was not the reason for building it
 * but is worth recording. The emitted trace puts a whole layer's misses at one instant --
 * 502 commands per instant on arm 22, up to 2,904 -- because the emitter has no service
 * model. MQSim's transaction scheduler degrades badly on a backlog that deep: the ASCII path
 * managed 47 completions per second of wall clock, against 6,600 for the same device handed
 * one expert at a time. The real tier reads one expert at a time; so does this.
 *
 * THE SHAPE OF A FORWARD PASS, and every term in it is measured rather than assumed:
 *
 *     for each MoE layer l:
 *         for each expert the layer routed to and the pool did not hold, IN ORDER:
 *             submit its commands            <- the device decides when these land
 *             wait for all of them
 *             wait Host_Per_Expert_us        <- the slot install and the H2D copy
 *         wait Layer_Compute_us              <- the fused kernel
 *
 * The serialisation is not a modelling choice; it is what the reference does. Its read log
 * puts 73.2% of the run inside a read, and its layer time is linear in the miss count to
 * R^2 0.987 -- which is only possible if the reads do not overlap.
 *
 * See docs/MQSIM-FLOW.md for the four registration points. The submodule is NOT modified;
 * rig/build-mqsim-moe-flow.sh patches an out-of-tree copy and links libkvgen.a. */

#include <cstdio>
#include <deque>
#include <set>
#include <map>
#include <unordered_map>
#include <vector>
#include "IOFlowBase.h"
#include "IOFlowParameterSetMoe.h"
#include <kvgen/moe/workload.h>
#include <kvgen/moe/placement.h>

namespace Host_Components
{
class IOFlowMoe : public IOFlowBase
{
public:
	IOFlowMoe(const sim_object_id_type& name, uint16_t flow_id,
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
		const IOFlowParameterSetMoe& moe);
	~IOFlowMoe();

	HostIORequest* GenerateNextRequest() override;   
//unused: the flow submits from its own events
	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
	void GetStatistics(Utils::WorkloadStatistics& stats) override;
	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;

private:
	/* One expert the pool did not hold, and the commands it takes. The device ceiling splits
	 * a 16.50 MiB expert into 132 of them at this box's 128 KiB; getting that split wrong is
	 * invisible in every byte- and hit-level check and wrong by a factor in the op count. */
	struct Fetch
	{
		kvgen::layer_id_t layer;
		kvgen::expert_uid_t uid;
		std::vector<kvgen::IoOp> ops;
		uint32_t remaining = 0;                 //commands still in the device
		sim_time_type started = 0;
	};

	void nvmeConsumeIoRequest(CompletionQueueEntry*) override;
	void sataConsumeIoRequest(HostIORequest*) override;
	/* The tail shared by both completion entry points, once each has looked its
	 * own request up in inflight_ (by command id via findOutstandingRequest for
	 * NVMe, by the request pointer directly for SATA) and delegated to the base
	 * class. */
	void finishFetchCompletion(bool ours, size_t fetch_index);
	void pullStep();                 //ask the engine for the next forward pass
	void submitFetch(size_t i);      //submit one expert's commands
	void releaseSlots();             //free the slots of experts now installed
	void pumpFetches();              //issue every fetch the lookahead and window allow
	bool advanceCompute();           //run every layer now due; true when the pass is over
	void finishStep();               //write the pass's row and ask for end + 1
	void completePass();             //the last layer computed: finish, and go idle for the next
	void advance(sim_time_type at);  //wake this flow up at `at`

	IOFlowParameterSetMoe moe_;
	kvgen::moe::ExpertPlacement place_;
	kvgen::moe::MoeWorkload w_;

	std::vector<Fetch> queue_;       //this pass's fetches, in the order the tier issues them
	size_t qi_ = 0;                  //the next fetch to issue
	size_t done_count_ = 0;
	uint32_t inflight_fetches_ = 0;
	/* Which FETCH each request belongs to, keyed by the request POINTER: the NVMe command id
	 * is assigned inside submitIoRequest() and reused after completion, so it is not stable. */
	std::unordered_map<HostIORequest*, size_t> inflight_;
	/* When each in-flight expert's slot frees. A fetch holds its slot until the expert is
	 * INSTALLED -- the read plus the copy after it -- because the destination buffer is not
	 * free before then. FIFO: the copy engine is a single path. */
	std::deque<kvgen::time_ns_t> slot_frees_;
	std::map<kvgen::layer_id_t, uint32_t> layer_outstanding_;
	std::map<kvgen::layer_id_t, kvgen::time_ns_t> layer_installed_;
	kvgen::time_ns_t host_free_ = 0;          //the copy engine
	kvgen::time_ns_t compute_busy_until_ = 0; //the fused kernel

	/* A5.6 P6-5.  The very first pass's compute-start time, captured once (see
	 * where compute_busy_until_ is (re-)seeded to Simulator->Time() at the start
	 * of each pass, in IOFlowMoe.cpp) and never overwritten again -- unlike
	 * compute_busy_until_ itself, which is reseeded every pass and is read for
	 * its LATEST value instead (see latestWorkloadEventOverride). -1 means no
	 * pass has started yet. This is the one piece of state P6-5's
	 * "compute before first I/O" requirement needs that the engine did not
	 * already track for its own purposes. */
	kvgen::time_ns_t first_compute_start_ns_ = -1;
	sim_time_type earliestWorkloadEventOverride() const override;
	sim_time_type latestWorkloadEventOverride() const override;

	kvgen::time_ns_t layer_compute_ns_ = 0;
	kvgen::time_ns_t host_per_expert_ns_ = 0;
	kvgen::layer_id_t first_layer_ = 0, last_layer_ = 0;   //the model's MoE layer span
	/* The last layer whose compute has FINISHED, in simulator time. Everything in this flow
	 * is in simulator time, including compute -- an earlier attempt kept an analytic compute
	 * clock beside it and the two drifted, which let a fetch start before the compute it was
	 * supposed to wait for and made every pass 29 ms fast. */
	kvgen::layer_id_t computed_through_ = 0;
	uint32_t lookahead_ = 0, max_inflight_ = 1;

	// fetch_start_ confirmed dead -- no reference anywhere in this class.
	sim_time_type step_start_ = 0, step_device_ns_ = 0;
	/* An explicit state machine, because the first version was a chain of ifs over
	 * (qi_, queue_.size(), a tail flag) and it SPAN: finishStep did not clear the flag, so
	 * every wake-up re-finished the same pass and no further pass was ever pulled. */
	enum class Phase { IDLE, FETCHING, DONE };
	Phase phase_ = Phase::IDLE;
	kvgen::step_id_t step_id_ = 0;
	int step_phase_ = 0;
	int64_t step_request_ = -1;
	uint32_t step_tokens_ = 0;
	// step_index_ confirmed dead -- no reference anywhere in this class.
	uint64_t steps_done_ = 0;
	uint64_t submitted_ = 0, completed_ = 0, fetches_ = 0;
	/* Stage 5F, Part 14. What the GENERATOR asked for, counted where a pass's queue is
	 * built, so it can be compared with what was submitted and completed. The KV drain
	 * defect was invisible precisely because the flow reported only what it managed to
	 * submit, and submitted == completed made that look complete:
	 *
	 *   Fetches_Generated  == Expert_Fetches (every logical fetch finished)
	 *   Commands_Generated == Device_Commands_Submitted + Commands_Pending_At_End
	 *   Commands_Submitted == Commands_Completed
	 *   Commands_Pending_At_End == 0 and Commands_Outstanding_At_End == 0
	 *
	 * One logical expert fetch fans out into ceil(expert_bytes / xfer) commands, further
	 * split at max_sectors_per_io, so fetches and commands are NOT one-to-one and are
	 * reported separately rather than asserted equal. */
	uint64_t fetches_generated_ = 0, commands_generated_ = 0;
	sim_time_type sum_fetch_ns_ = 0, max_fetch_ns_ = 0;

	std::FILE* steps_out_ = nullptr;
	std::FILE* fetches_out_ = nullptr;
	/* Every instant at which a wake-up is already registered with the engine. (The KV flow
	 * re-registered on every completion and stepped its engine thousands of times per
	 * millisecond of simulated time, racing ahead of the device until every lookup missed;
	 * this flow steps its engine only in IDLE, so a wake is cheap -- but not free, below.)
	 * advance() adds
	 * one event per DISTINCT instant and never a second at the same one; the handler removes
	 * the instant it fires at. The previous bookkeeping -- one flag and one time -- was reset
	 * at each wake, so every wake that then asked for the same future instant registered
	 * ANOTHER event there: under a DPU completing four experts out of order the pile grew by
	 * one per completion and moved from slot-free to slot-free, O(n^2) events, 0.5 ms of
	 * simulated time per 6 s of wall clock (2026-09-14). */
	std::set<kvgen::time_ns_t> pending_wakes_;
};
} // namespace Host_Components

#endif
