#ifndef IOFLOWBASE_H
#define IOFLOWBASE_H

#include <string>
#include <iostream>
#include <unordered_map>
#include <set>
#include <list>
#include <vector>
#include "../../sim/Sim_Defs.h"
#include "../../sim/SimObject.h"
#include "../../sim/SimReporter.h"
#include "../../sim/ConsolePrint.h"
#include "../../sim/Sim_Defs.h"
#include "../../communication/CommunicationDefinitions.h"
#include "../../communication/PCIeNode.h"
#include "../../communication/PCIeRootComplex.h"
#include "../../ssd/SSD_Defs.h"
#include "../../ssd/Host_Interface_Defs.h"
#include "../HostIORequest.h"
#include "../../utils/WorkloadStatistics.h"

namespace Host_Components { class SATAHBA; }
#include "../../storage_subsystem/StreamParameterSet.h"

namespace Host_Components
{
	struct NVMeQueuePair
	{
		uint16_t Submission_queue_head;
		uint16_t Submission_queue_tail;
		uint16_t Submission_queue_size;
		uint64_t Submission_tail_register_address_on_device;
		uint64_t Submission_queue_memory_base_address;
		uint16_t Completion_queue_head;
		uint16_t Completion_queue_tail;
		uint16_t Completion_queue_size;
		uint64_t Completion_head_register_address_on_device;
		uint64_t Completion_queue_memory_base_address;
	};

/* A5.4 P4 shared queue-capacity fix.  See SATA_SQ_FULL (SATAHBA.h) for the
 * full root-cause explanation -- this is its NVMe twin, with one structural
 * difference: NVMeQueuePair itself has no outstanding-command map (unlike
 * NCQControlStructure, which embeds one), so the occupancy source has to be
 * passed in rather than read off Q. MAP is always
 * IOFlowBase::nvme_software_request_queue (or DeviceManagerBackendQueuePair's
 * identically-shaped nvme_software_request_queue_): one entry per command
 * currently admitted and not yet completed, inserted/erased at exactly the
 * admit/retire instants, so its size is the true physical occupancy
 * regardless of where head/tail sit. Submission_queue_head/tail and
 * NVME_UPDATE_SQ_TAIL below are unchanged: addressing and doorbell writes are
 * not this fix's concern. */
#define NVME_SQ_FULL(Q, MAP) ((MAP).size() >= (Q).Submission_queue_size)
#define NVME_UPDATE_SQ_TAIL(Q)  Q.Submission_queue_tail++;\
						if (Q.Submission_queue_tail == Q.Submission_queue_size)\
							nvme_queue_pair.Submission_queue_tail = 0;

	/* DELAYED_COMPLETION_READY carries a completion queue entry that is visible to
	 * the host but that host software has not looked at yet.  Every flow's
	 * ExecuteSimulatorEvent must forward it to HandleDelayedCompletion: these
	 * switches have no default case, so an unhandled type is silently dropped --
	 * and dropping this one loses the completion, its command identifier and its
	 * submission-queue credit. */
	enum class IOFlowEventTypes : int { GENERATE_REQUEST, DELAYED_REQUEST_READY, DELAYED_COMPLETION_READY };
	class IOFlowBase : public MQSimEngine::SimObject, public MQSimEngine::SimReporter, public Communication_Components::PCIeNode
	{
	public:
		// Called by HostSystem before the simulation starts.
		void EnablePerRequestLogging(bool on) { per_request_logging_enabled_ = on; }
		IOFlowBase(const sim_object_id_type &name,
			uint16_t flow_id,
			LHA_type start_lsa_on_device,
			LHA_type end_lsa_address_on_device,
			uint16_t io_queue_id,
			uint16_t nvme_submission_queue_size,
			uint16_t nvme_completion_queue_size,
			IOFlowPriorityClass::Priority priority_class,
			sim_time_type stop_time,
			double initial_occupancy_ratio,
			unsigned int total_requets_to_be_generated,
			HostInterface_Types SSD_device_type,
			Communication_Components::PCIeRootComplex * pcieRootComplex,
			Host_Components::SATAHBA* sata_hba,
			bool enabled_logging,
			sim_time_type logging_period,
			std::string logging_file_path,
			uint16_t fdpReclaimGroupIdentifier,
			uint16_t fdpPlacementHandle,
			int printPlaceHolder,
			ConsolePrint* consolePrint,
			Host_Completion_Check_Mode host_completion_check_mode = Host_Completion_Check_Mode::POLLING,
			sim_time_type host_completion_check_delay = 0,
			sim_time_type host_request_submission_delay = 0);
		virtual ~IOFlowBase();
		void StartSimulation() override;
		IOFlowPriorityClass::Priority PriorityClass() { return priority_class; }
		virtual HostIORequest* GenerateNextRequest() = 0;
		SubmissionQueueEntry* NVMeReadSqe(uint64_t address);
		const NVMeQueuePair* GetNvmeQueuePairInfo();
		LHA_type GetStartLsaOnDevice();
		LHA_type GetEndLsaAddressOnDevice();
		uint32_t GetGeneratedRequestCount();
		uint32_t GetServicedRequestCount();//in microseconds
		uint32_t GetDeviceResponseTime();//in microseconds
		uint32_t GetMinDeviceResponseTime();//in microseconds
		uint32_t GetMaxDeviceResponseTime();//in microseconds
		double GetDeviceResponseTimeRead();//in microseconds
		double GetDeviceResponseTimeWrite();//in microseconds
		uint32_t GetEndToEndRequestDelay();//in microseconds
		uint32_t GetMinEndToEndRequestDelay();//in microseconds
		uint32_t GetMaxEndToEndRequestDelay();//in microseconds
		double GetEndToEndRequestDelayRead();//in microseconds
		double GetEndToEndRequestDelayWrite();//in microseconds
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;
		virtual void GetStatistics(Utils::WorkloadStatistics& stats) = 0;
		/* The flow's configured FDP reclaim group and placement handle.  Not part of
		 * GetStatistics because every flow subclass implements that separately and
		 * this must not depend on each remembering to copy two more fields. */
		void FillFdpPlacementIdentifier(Utils::WorkloadStatistics& stats) const
		{
			stats.Fdp_placement_identifier.reclaimGroupIdentifier = fdpReclaimGroupIdentifier_;
			stats.Fdp_placement_identifier.placementHandle = fdpPlacementHandle_;
			stats.Has_fdp_placement_identifier = true;
		}
		/* ---- A5.1 / Phase 3: oversized host requests ----------------------------
		 *
		 * THE CEILING IS 65535 SECTORS, NOT 65536.  Both host encoders write the
		 * transfer length as ((uint16_t)LBA_count) & 0xffff -- IOFlowBase's own NVMe
		 * SQE build and SATAHBA::ReadNcqEntry -- and both device decoders use that
		 * value DIRECTLY as sizeInSectors.  MQSim's field is therefore the actual
		 * sector count and is NOT NVMe's zero-based NLB: 0 means zero sectors, so the
		 * largest expressible transfer is 65535 and a 65536-sector command encodes as
		 * zero.  A 70,000-sector request used to encode as 70000 & 0xffff = 4464 and
		 * the device serviced 4,464 sectors while the host reported 35.84 MB.
		 *
		 * Splitting lives HERE, in the common submission path, ahead of protocol
		 * command encoding, so every generator gets it -- not in KvGen, KV-session or
		 * MoE, and not in the controller or the NAND model. */
		static const unsigned int kMaxSectorsPerHostCommand = 65535u;

		/* Maximum-sized chunks followed by the remainder, ascending.  A pure function
		 * of (start, count, ceiling) so the extent arithmetic can be checked without a
		 * simulator: the children must cover the parent exactly, with no gap, overlap,
		 * duplication or truncation. */
		static std::vector<std::pair<LHA_type, unsigned int> > SplitExtents(
			LHA_type start_lba, unsigned int sectors, unsigned int max_sectors);

		void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override;
		void* ReadMessagePayload(uint64_t address) override;
		virtual void sataConsumeIoRequest(HostIORequest* request);  // public so SATAHBA can call it
		/* THE place SATAHBA calls now, instead of deliverSataCompletion or
		 * sataConsumeIoRequest directly: the SATA twin of what ConsumePcieMessage
		 * does for NVMe. The completion is visible to the DEVICE/transport the
		 * instant SATAHBA finishes its own bookkeeping (NCQ head, command-id
		 * recycling -- all already done by the time this is called), but host
		 * SOFTWARE has not yet detected and acted on it; Host_Completion_Check_Delay
		 * is how long that takes, exactly as it is for NVMe. With no delay
		 * configured, this calls deliverSataCompletion in place, same call path,
		 * same event order, as if this function did not exist. */
		void ConsumeSataCompletion(HostIORequest* request);
		/* The SATA twin of deliverNvmeCompletion, reached only through
		 * ConsumeSataCompletion above (directly, or after its delay elapses via
		 * HandleDelayedCompletion). An unsplit request (the overwhelming common
		 * case -- anything at or under kMaxSectorsPerHostCommand) is unaffected: this
		 * finds no entry in child_to_parent_ and calls sataConsumeIoRequest(settled)
		 * immediately. Only a split request's children are actually aggregated
		 * here, exactly as deliverNvmeCompletion aggregates NVMe's. */
		void deliverSataCompletion(HostIORequest* settled);
		/* SATA has no per-flow submission queue of its own -- SATAHBA is the single
		 * shared PCIe endpoint that encodes every command, for every flow, into an
		 * NVMe-shaped SubmissionQueueEntry (see SATAHBA::ReadNcqEntry). A WRITE command
		 * still needs a per-command host-memory address the device can later read back
		 * through ReadMessagePayload, exactly as NVMeReadSqe allocates one for the NVMe
		 * path. SATAHBA does not own pending_write_data_buffers_, so it calls back into
		 * the owning flow (by Source_flow_id) to allocate and register the address. */
		uint64_t RegisterSataWriteDataBuffer(HostIORequest* request);
	protected:
		uint16_t flow_id;
		double initial_occupancy_ratio;//The initial amount of valid logical pages when pereconditioning is performed
		sim_time_type stop_time;//The flow stops generating request when simulation time reaches stop_time
		unsigned int total_requests_to_be_generated;//If stop_time is zero, then the flow stops generating request when the number of generated requests is equal to total_req_count
		HostInterface_Types SSD_device_type;
		Communication_Components::PCIeRootComplex* pcieRootComplex_;
		Host_Components::SATAHBA* sata_hba;
		LHA_type start_lsa_on_device, end_lsa_on_device;

		void submitIoRequest(HostIORequest*);
		/* The delay-or-immediate step, shared by a whole unsplit request and by each
		 * physical child.  Host_Request_Submission_Delay applies to EVERY child
		 * independently and the children are registered at the same instant, so their
		 * delays overlap rather than summing, and no parent-level delay is added. */
		void submitIoRequestWithDelay(HostIORequest*);
		void submitIoRequestImmediate(HostIORequest*);

		/* ---- parent/child bookkeeping, owned entirely by this common layer --------
		 *
		 * The logical parent is the HostIORequest the generator submitted.  It is
		 * never handed to the device: its children are.  The generator is notified
		 * once, with its own original pointer, after every child has settled.
		 * Generators are not aware that any of this happened. */
		struct SplitParentState
		{
			unsigned int children_total{ 0 };
			unsigned int children_outstanding{ 0 };
			unsigned int children_failed{ 0 };
			unsigned int sectors_settled{ 0 };   //summed from the children, never the parent
			bool any_child_failed{ false };
			bool enqueue_stamped{ false };
		};
		std::unordered_map<HostIORequest*, SplitParentState> split_parents_;
		std::unordered_map<HostIORequest*, HostIORequest*> child_to_parent_;

		/* The single funnel every NVMe completion passes through, so the parent/child
		 * decision is made in ONE base-owned place and the virtual
		 * nvmeConsumeIoRequest keeps its existing meaning: one call, one logical
		 * request, for the generator to attribute. */
		void deliverNvmeCompletion(CompletionQueueEntry* cqe);
		void splitAndSubmitIoRequest(HostIORequest* parent);
		void settleChildTransport(CompletionQueueEntry* cqe, HostIORequest* child);
		/* Whether the device reported this command as failed.  MQSim's completion
		 * entry carries a phase tag only (SF_P), so there is no device failure status
		 * to read and this is always false in a simulation; it is a seam a test double
		 * overrides to drive the aggregator, NOT an invented device error mechanism. */
		virtual bool childCompletionFailed(const CompletionQueueEntry*) const { return false; }
		/* The SATA twin of childCompletionFailed above, for deliverSataCompletion's
		 * fault injection: SATA's completion contract hands a HostIORequest*, never a
		 * CompletionQueueEntry, so the seam takes the type the aggregator actually has. */
		virtual bool childCompletionFailed(const HostIORequest*) const { return false; }
		/* The SATA twin of settleChildTransport. Deliberately smaller: SATAHBA itself
		 * already does ALL of a non-last child's transport bookkeeping -- command-id
		 * recycling, NCQ completion-head advance, draining anything the queue had held
		 * back -- unconditionally, once per physical command, before it ever calls in
		 * (see SATAHBA::ExecuteSimulatorEvent's CONSUME_IO_REQUEST case). The one thing
		 * that is this flow's own, not SATAHBA's, is the per-command write-data buffer,
		 * which a child settled here never reaches sataConsumeIoRequest to release. */
		void settleSataChildTransport(HostIORequest* child);

		//Phase 3 accounting. Logical requests and physical commands are separate.
		uint64_t STAT_logical_requests_submitted_{ 0 };
		uint64_t STAT_logical_requests_split_{ 0 };
		uint64_t STAT_child_commands_generated_{ 0 };
		uint64_t STAT_child_commands_completed_{ 0 };
		uint64_t STAT_child_commands_failed_{ 0 };
		uint64_t STAT_logical_requests_failed_{ 0 };
		uint64_t STAT_partial_write_outcomes_{ 0 };
		//One consolidated line per flow at end of simulation; never per child.
		void reportSplittingSummary();
		void HandleDelayedSubmit(MQSimEngine::SimEvent*);
		/* Host software has now noticed the completion entry this event carries.
		 * Runs the ordinary consumption path, unchanged, at the later time. */
		void HandleDelayedCompletion(MQSimEngine::SimEvent*);
		virtual void nvmeConsumeIoRequest(CompletionQueueEntry*);

		/* Completion-identifier lookup.  Both exist so that no caller has to reach
		 * for operator[] on nvme_software_request_queue, which on an identifier that
		 * names no outstanding request silently INSERTS a null entry and leaves the
		 * caller holding it (N-4).
		 *
		 * findOutstandingRequest  -- for callers that legitimately tolerate an
		 *   identifier that is not theirs.  Returns nullptr without touching the map.
		 * requireOutstandingRequest -- for the completion path proper, where the
		 *   identifier MUST name a live request.  An absent or null entry is an
		 *   internal protocol violation, not a condition to recover from: it means
		 *   the device completed something the host never submitted, completed it
		 *   twice, or corrupted the identifier.  Diagnoses and terminates, following
		 *   the PRINT_ERROR convention used for invariant failures throughout. */
		HostIORequest* findOutstandingRequest(host_command_identifier_type command_identifier) const;
		HostIORequest* requireOutstandingRequest(host_command_identifier_type command_identifier);

		//NVMe host-to-device communication variables
		IOFlowPriorityClass::Priority priority_class;
		NVMeQueuePair nvme_queue_pair;
		uint16_t io_queue_id;
		uint16_t nvme_submission_queue_size;
		uint16_t nvme_completion_queue_size;
		std::set<uint16_t> available_command_ids;
		std::vector<HostIORequest*> request_queue_in_memory;
		std::list<HostIORequest*> waiting_requests;//The I/O requests that are still waiting to be enqueued in the I/O queue (the I/O queue is full)
		/* Keyed by the NVMe command identifier the request was submitted under --
		 * an identity, never a time.  See host_command_identifier_type (N-07). */
		std::unordered_map<host_command_identifier_type, HostIORequest*> nvme_software_request_queue;//The I/O requests that are enqueued in the I/O queue of the SSD device
		void nVMeUpdateAndSubmitCompletionQueueTail();

		//Variables used to collect statistics
		unsigned int STAT_generated_request_count, STAT_generated_read_request_count, STAT_generated_write_request_count;
		unsigned int STAT_ignored_request_count;
		unsigned int STAT_serviced_request_count, STAT_serviced_read_request_count, STAT_serviced_write_request_count;
		sim_time_type STAT_sum_device_response_time, STAT_sum_device_response_time_read, STAT_sum_device_response_time_write;
		sim_time_type STAT_min_device_response_time, STAT_min_device_response_time_read, STAT_min_device_response_time_write;
		sim_time_type STAT_max_device_response_time, STAT_max_device_response_time_read, STAT_max_device_response_time_write;
		sim_time_type STAT_sum_request_delay, STAT_sum_request_delay_read, STAT_sum_request_delay_write;
		sim_time_type STAT_min_request_delay, STAT_min_request_delay_read, STAT_min_request_delay_write;
		sim_time_type STAT_max_request_delay, STAT_max_request_delay_read, STAT_max_request_delay_write;
		sim_time_type STAT_transferred_bytes_total, STAT_transferred_bytes_read, STAT_transferred_bytes_write;

		/* A5.6 P6-5 (A4STAT-04).  The WORKLOAD OBSERVATION WINDOW, distinct from
		 * the legacy lifetime denominator (Simulator->Time() at report time, used
		 * unchanged by IOPS/Bandwidth below -- see ReportResultsInXML, where it is
		 * now explicitly labelled "lifetime").
		 *
		 * first_workload_event_time_/last_workload_event_time_ bound this flow's
		 * own observed activity: by default (every flow that does not override
		 * earliestWorkloadEventOverride/latestWorkloadEventOverride) the window is
		 * [this flow's first submitIoRequest call, this flow's last logical
		 * completion] -- the earliest and latest points this BASE CLASS can
		 * truthfully observe without inventing a timestamp no flow tracks. For a
		 * flow with no compute phase of its own (Synthetic, TraceBased, KvGen,
		 * KV-session), that IS the workload: there is nothing earlier or later to
		 * exclude. MoE overrides both hooks with its own already-tracked compute
		 * schedule (see IOFlowMoe.h), since it alone models computation that can
		 * precede its first fetch or follow its last one.
		 *
		 * Never advances backwards past its own first value, and never second-
		 * guesses a flow's override: this class takes the EARLIEST of its own
		 * first observation and the override's (if the override ever returns one)
		 * for the start, and the LATEST of its own last observation and the
		 * override's for the end -- so an override can only widen the window a
		 * flow's own base-class activity already established, never narrow it. */
		bool workload_window_observed_ = false;
		sim_time_type first_workload_event_time_ = 0;
		sim_time_type last_workload_event_time_ = 0;
		void noteWorkloadEventStart(sim_time_type t);
		void noteWorkloadEventEnd(sim_time_type t);
		/* -1 (returned as the all-ones sentinel of an unsigned type) means "this
		 * flow has nothing to report here" -- not a real timestamp of zero, which
		 * is why these are never consulted without first checking for it. Only
		 * MoE overrides either; every other flow keeps the base implementation. */
		static constexpr sim_time_type kNoWorkloadEventOverride = (sim_time_type)(-1);
		virtual sim_time_type earliestWorkloadEventOverride() const { return kNoWorkloadEventOverride; }
		virtual sim_time_type latestWorkloadEventOverride() const { return kNoWorkloadEventOverride; }
		// The effective window, folding in whichever override (if any) applies.
		// Returns false (and leaves start/end untouched) when this flow has no
		// observed activity at all -- an empty or zero-request workload.
		bool EffectiveWorkloadWindow(sim_time_type& start, sim_time_type& end) const;

		int progress;
		int next_progress_step = 0;

		//Variables used to log response time changes
		bool enabled_logging;
		sim_time_type logging_period;
		sim_time_type next_logging_milestone;
		std::string logging_file_path;
		std::ofstream log_file;
		/* One row per completed host request, gated by HostParameterSet::Enable_PerRequest_Logging.
		 * Per flow, not shared: each flow owns its own stream and its own file. The
		 * period-averaged log_file above cannot say when an individual request finished. */
		std::ofstream per_request_log;
		/* Set once by HostSystem from HostParameterSet::Enable_PerRequest_Logging.
		 * Held per flow rather than read from the host parameter set at each completion:
		 * the flow owns its own stream, and this keeps IOFlowBase from depending on the
		 * host configuration class at all - which the focused unit tests that link this
		 * flow without it rely on. */
		bool per_request_logging_enabled_ = false;
		void writePerRequestLogRow(const HostIORequest* request,
			sim_time_type device_response_time, sim_time_type request_delay);
		uint32_t getDeviceResponseTimeShortTerm();//in microseconds
		uint32_t getEndToEndRequestDelayShortTerm();//in microseconds
		sim_time_type STAT_sum_device_response_time_short_term, STAT_sum_request_delay_short_term;
		unsigned int STAT_serviced_request_count_short_term;

		//FDP parameters
		uint16_t fdpReclaimGroupIdentifier_;
		uint16_t fdpPlacementHandle_;
		int printPlaceHolder_;
		ConsolePrint* consolePrint_;

		//Host request processing (added to end-to-end latency)
		Host_Completion_Check_Mode host_completion_check_mode_;
		sim_time_type host_completion_check_delay_;

		//Host request submission: delay before request can be submitted (ns)
		sim_time_type host_request_submission_delay_;

		// Stable dummy host buffers keyed by the unique PRP address of every
		// outstanding write.  A single pending pointer is not sufficient when
		// queue depth is greater than one.
		std::unordered_map<uint64_t, std::vector<char>> pending_write_data_buffers_;
	};
}

#endif // !IOFLOWBASE_H
