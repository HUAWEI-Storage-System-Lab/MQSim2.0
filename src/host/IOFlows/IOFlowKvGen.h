#ifndef IOFLOWKVGEN_H
#define IOFLOWKVGEN_H

/* The KV-cache workload engine running INSIDE MQSim: the closed loop.
 *
 * The ASCII trace path is open loop -- kvgen_emit decides every submission time from its own
 * stage-6 model and the simulator replays them, so the device can never change the workload.
 * Here libkvgen.a runs as a host I/O flow, and the device's completions decide when a chunk
 * becomes readable and when a request's restore is done. Two consequences that the open-loop
 * path cannot produce:
 *
 *   a write is not readable until the DEVICE says it landed (CompleteWrite), so the reuse a
 *   trace claims is only achieved if storage kept up. Measured open-loop on sg-gapped, hits
 *   already fall 3,969 -> 3,913 between concurrency 1 and 16 under the analytic model; with
 *   the device in the loop that number becomes a property of the drive.
 *
 *   a request holds its concurrency slot until its slowest restore read completes
 *   (CompleteRead), so a slow device throttles admission -- the offered load stops being an
 *   input and becomes a result.
 *
 * See docs/MQSIM-FLOW.md. The submodule is NOT modified; rig/build-mqsim-kvgen.sh patches an
 * out-of-tree copy at the four registration points and links this against libkvgen.a. */

#include <map>
#include <unordered_map>
#include <vector>
#include "IOFlowBase.h"
#include "IOFlowParameterSetKvGen.h"
#include <kvgen/workload.h>

namespace Host_Components
{
class IOFlowKvGen : public IOFlowBase
{
public:
	IOFlowKvGen(const sim_object_id_type& name, uint16_t flow_id,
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
		const IOFlowParameterSetKvGen& kv);
	~IOFlowKvGen();

	HostIORequest* GenerateNextRequest() override;   
//unused: the engine submits from the event
	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
	void GetStatistics(Utils::WorkloadStatistics& stats) override;
	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;

private:
	void nvmeConsumeIoRequest(CompletionQueueEntry*) override;
	void sataConsumeIoRequest(HostIORequest*) override;
	/* The tail shared by both completion entry points, once each has looked its
	 * own request up in inflight_ (by command id via findOutstandingRequest for
	 * NVMe, by the request pointer directly for SATA) and delegated to the base
	 * class. */
	void finishCompletion(bool ours, const kvgen::IoOp& op);
	void step();                            //one engine event, submitting whatever it produces
	/* --limit is enforced by the CALLER in kvgen_emit (tools/kvgen_emit.cpp:823), not inside
	 * the engine, so the flow has to do the same or it replays the whole trace. Under
	 * Gpu_Sched the engine also holds it (KvWorkload::SetRequestLimit). */
	bool workloadDone() const;
	void scheduleStep(sim_time_type not_before);
	//the engine's next event time, and whether it is due (gates step())
	sim_time_type engineNextTime() const;
	bool engineDue(sim_time_type now) const;
	/* The per-request serving result, written at the end of the run. This is the file the
	 * closed-loop figure is drawn from, and it exists because the alternative -- joining a
	 * device trace to a latency estimate computed afterwards by a separate script -- is
	 * exactly the open loop the flow replaces. */
	void writeLatencyCsv() const;

	IOFlowParameterSetKvGen kv_;
	kvgen::KvWorkload w_;
	/* The op behind each request in flight, keyed by the request POINTER: the NVMe command id
	 * is assigned inside submitIoRequest() and reused after completion, so it is not a stable
	 * key. */
	std::unordered_map<HostIORequest*, kvgen::IoOp> inflight_;
	std::vector<kvgen::IoOp> ops_;
	/* Ops the engine stamped LATER than the simulator's now: the second request's reads in a
	 * pass (issued when the connector reaches it), writes behind the dispatcher's per-put
	 * cost. Held here and submitted at their time. Until 2026-09-15 they were submitted at
	 * once, so a restore could complete BEFORE its issue time (Max_Restore_Latency wrapped
	 * negative) and the device's time hid behind the connector's copy. Ordered by time;
	 * emplace keeps ops with equal time in engine order, as the old stable sort did. */
	std::multimap<kvgen::time_ns_t, kvgen::IoOp> pending_;
	void submitDue(sim_time_type now);
	/* One DEALLOCATE as TRIM commands of at most kMaxSectorsPerHostCommand sectors;
	 * IOFlowBase refuses an oversized TRIM. */
	void submitTrim(const kvgen::IoOp& o);
	sim_time_type earliestPending() const;
	/* submitted_/completed_ count data ops only. trims_*: trim ops requested, device
	 * commands issued, ops split into several commands, commands completed. */
	uint64_t submitted_ = 0, completed_ = 0, trims_requested_ = 0;
	uint64_t trims_issued_ = 0, trims_split_ = 0, trims_completed_ = 0;
	/* Every op the engine has handed this flow, counted where it enters pending_. Reported
	 * as Ops_Generated alongside Ops_Pending_At_End so that
	 *
	 *   Ops_Generated == Ops_Submitted + Trim_Requested + Ops_Pending_At_End
	 *
	 * is checkable from the result file alone, and a non-zero Ops_Pending_At_End names
	 * dropped work instead of hiding it. Before the drain fix this flow lost 86-98% of its
	 * operations while Ops_Submitted and Ops_Completed agreed with each other, so the run
	 * looked complete and self-consistent; nothing in the output could contradict it. */
	uint64_t generated_ops_ = 0;
	sim_time_type max_restore_ns_ = 0, sum_restore_ns_ = 0;
	uint64_t restore_count_ = 0;
	/* The engine stamps an op at the TRACE's time; the simulator completes it at the
	 * DEVICE's time. If the device falls behind, those two clocks separate, and a
	 * completion reported in simulator time lands in the future of every later lookup --
	 * which would make writes permanently invisible. Measured, not assumed. */
	sim_time_type max_skew_ns_ = 0, sum_skew_ns_ = 0;
	uint64_t skew_n_ = 0;
	/* At most ONE engine step may be pending. Re-registering on every completion stepped the
	 * engine once per completed op, so it raced through the whole trace while the simulator
	 * clock barely moved: its lookups ran at 1.0-5.9 s of engine time while the device was
	 * still completing writes stamped 585 ms, and every one of them missed. step_event_ and
	 * step_at_ name the pending step so scheduleStep() can move it earlier. */
	bool step_scheduled_ = false;
	MQSimEngine::SimEvent* step_event_ = nullptr;
	sim_time_type step_at_ = 0;
	/* Whether the end-of-limit decode flush has run. Set once, in step(), and part of
	 * scheduleStep()'s termination condition so the flow always gets the one wake-up
	 * that flush needs. See the comment at the flush itself. */
	bool decode_flushed_ = false;
};
} // namespace Host_Components

#endif
