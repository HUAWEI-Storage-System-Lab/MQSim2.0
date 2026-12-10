#ifndef HOSTINTERFACESATA_H
#define HOSTINTERFACESATA_H

#include "HostInterfaceBase.h"
#include "Host_Interface_Defs.h"
#include "UserRequest.h"

namespace SSD_Components
{
	enum class HostInterfaceSATA_EventType { DELAYED_REQUEST_READY = 100 };

#define SATA_STREAM_ID ((stream_id_type)(0))
	class InputStreamSATA : public InputStreamBase
	{
	public:
		InputStreamSATA(LHA_type start_logical_sector_address, LHA_type end_logical_sector_address,
			uint64_t submission_queue_base_address, uint64_t completion_queue_base_address) : InputStreamBase(),
			Start_logical_sector_address(start_logical_sector_address), End_logical_sector_address(end_logical_sector_address),
			Submission_queue_base_address(submission_queue_base_address), Completion_queue_base_address(completion_queue_base_address),
			Submission_head(0), Submission_head_informed_to_host(0), Submission_tail(0), Submission_backlog(0),
			Completion_head(0), Completion_tail(0),
			Completion_queue_occupancy(0), InProgressRequests(0) {}
		~InputStreamSATA();
		LHA_type Start_logical_sector_address;
		LHA_type End_logical_sector_address;
		uint64_t Submission_queue_base_address;
		uint64_t Completion_queue_base_address;
		uint16_t Submission_head;
		uint16_t Submission_head_informed_to_host;//To avoide race condition, the submission head must not be informed to host until the request info of the head is successfully arrived
		uint16_t Submission_tail;
		/* Workload Completion Accounting Check.  HostInterfaceSATA::FetchPendingRequests
		 * used Submission_head != Submission_tail as a proxy for "there is a
		 * doorbell-announced command still unfetched" -- the same
		 * sacrifice-one-slot circular-buffer convention as SATA_SQ_FULL, this
		 * time on the emptiness side: head and tail are both ring POSITIONS,
		 * wrapped modulo ncq_depth, so N deferred (cache-backpressure) fetches
		 * look identical to zero whenever N is a multiple of ncq_depth --
		 * guaranteed at ncq_depth 1 (both are always 0), and reachable at any
		 * depth under sustained backpressure. Measured end to end at depth 1: a
		 * command deferred by transient cache backpressure was never retried
		 * once the cache freed up, because head==tail==0 looked exactly like
		 * "nothing to fetch", and the run reported "Simulation complete" at
		 * exit 0 with most of the window permanently stuck. Submission_backlog
		 * is the explicit, never-wrapped count of doorbell-announced commands
		 * not yet fetched: incremented once per SubmissionQueueTailPointerUpdate
		 * call (every call announces exactly one newly-admitted host-side
		 * command), decremented once per successful fetch, in both the
		 * immediate path and FetchPendingRequests's catch-up path.
		 * Submission_head/Submission_tail are unchanged: they still address the
		 * submission-queue memory image and drive
		 * Submission_head_informed_to_host, a concern this fix does not touch. */
		unsigned int Submission_backlog;
		uint16_t Completion_head;
		uint16_t Completion_tail;
		/* A5.4 P4 shared queue-capacity fix.  InputStreamManagerSATA::HandleServicedRequest
		 * used to infer "completion queue full" from Completion_tail/Completion_head
		 * arithmetic (Completion_tail+1==Completion_head when wrapped, or
		 * Completion_tail-Completion_head==ncq_depth-1 otherwise) -- the same
		 * sacrifice-one-slot circular-buffer convention as SATA_SQ_FULL, with the
		 * same degenerate case: at ncq_depth 1, Completion_head and Completion_tail
		 * are BOTH always 0 (mod 1), so Completion_tail-Completion_head==ncq_depth-1
		 * (0==0) is true from the very first completion -- genuinely empty is
		 * indistinguishable from genuinely full, and the device never informs the
		 * host of a single completion. Measured end to end: a depth-1 run reported
		 * "Simulation complete" at exit 0 with 0 of 20 generated requests serviced.
		 * This counter is the explicit occupancy that arithmetic could not recover:
		 * incremented in informHostRequestCompleted (every entry the device actually
		 * posts), decremented in CompletionQueueHeadPointerUpdate (every entry the
		 * host acknowledges consuming -- exactly one per call, since the sole
		 * caller, IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail's SATA twin
		 * updateAndSubmitNcqCompletionInfo, advances by exactly one every time).
		 * Completion_head/Completion_tail are unchanged: they still address the
		 * completion-queue memory image and drive the SQ_Head field in each posted
		 * CQE, a concern this fix does not touch. */
		uint16_t Completion_queue_occupancy;
		std::list<UserRequest*> Waiting_user_requests;//The list of requests that have been fetch to the device queue and are getting serviced
		std::list<UserRequest*> Completed_user_requests;//The list of requests that are completed but have not been informed to the host due to full CQ
		std::list<UserRequest*> Waiting_write_data_transfers;//The list of write requests that are waiting for data
		uint16_t InProgressRequests;// the number of requests that are either being fetch from host or waiting in the device queue
	};

	class InputStreamManagerSATA : public InputStreamManagerBase
	{
	public:
		InputStreamManagerSATA(HostInterfaceBase* host_interface, uint16_t ncq_depth, LHA_type start_logical_sector_address, LHA_type end_logical_sector_address,
			bool fdpEnabled = false, uint16_t queue_fetch_size = 1);
		void SetNcqAddress(uint64_t submission_queue_base_address, uint64_t completion_queue_base_address);
		void SubmissionQueueTailPointerUpdate(uint16_t tail_pointer_value);
		void CompletionQueueHeadPointerUpdate(uint16_t head_pointer_value);
		void HandleNewArrivedRequest(UserRequest* request);
		void HandleArrivedWriteData(UserRequest* request);
		void HandleServicedRequest(UserRequest* request);
	private:
		void segmentUserRequest(UserRequest* user_request);
		void informHostRequestCompleted(UserRequest* request);
		uint16_t ncq_depth;
		/* A5.4 P4: mirrors InputStreamManagerNVMe::fdpEnabled_. Needed here because
		 * segmentUserRequest picks the NVMTransactionFlashWR overload that actually
		 * carries a placement identifier only when FDP is enabled -- see
		 * InputStreamManagerNVMe::segmentUserRequest, which this now matches. */
		bool fdpEnabled_;
		/* A5.4 P4 NCQ-capacity fix: mirrors InputStreamManagerNVMe's own
		 * Queue_fetch_size. Gates how many commands this stream may have
		 * IN-FLIGHT-BEING-FETCHED at once, in SubmissionQueueTailPointerUpdate --
		 * a DIFFERENT concurrency limit than ncq_depth (the native command queue's
		 * admission capacity, enforced separately by SATAHBA via SATA_SQ_FULL).
		 * This field was previously ABSENT: SubmissionQueueTailPointerUpdate fetched
		 * unconditionally (gated only by CanAcceptMoreUserIO()) and
		 * HostInterfaceSATA::FetchPendingRequests substituted ncq_depth for it --
		 * letting the device report fetch progress (and so the HBA's adopted
		 * Submission_queue_head) far ahead of how many commands had actually
		 * completed, which let SATA_SQ_FULL report "not full" long before the
		 * native queue's configured depth of genuinely outstanding commands was
		 * reached. See the NCQ-capacity-verification task for the measured
		 * violation (depth=4 configured, 18 simultaneously outstanding observed). */
		uint16_t queue_fetch_size_;
	};

	class RequestFetchUnitSATA : public RequestFetchUnitBase
	{
	public:
		RequestFetchUnitSATA(HostInterfaceBase* host_interface, uint16_t ncq_depth);
		void FetchNextRequest(stream_id_type stream_id);
		void FetchWriteData(UserRequest* request);
		void SendReadData(UserRequest* request);
		void SendCompletionQueueElement(UserRequest* request, uint16_t ncq_head_value);
		void ProcessPcieWriteMessage(uint64_t, void *, unsigned int);
		void ProcessPcieReadMessage(uint64_t, void *, unsigned int);
	private:
		uint16_t current_phase;
		uint32_t number_of_sent_cqe;
		uint16_t ncq_depth;
	};

	class HostInterfaceSATA : public HostInterfaceBase
	{
		friend class InputStreamManagerSATA;
		friend class RequestFetchUnitSATA;
	public:
		HostInterfaceSATA(const sim_object_id_type& id,
			const uint16_t ncq_depth, const LHA_type max_logical_sector_address, const unsigned int sectors_per_page, DataCacheManagerBase* cache,
			sim_time_type request_processing_delay_ns = 0, bool fdpEnabled = false, uint16_t queue_fetch_size = 1);
		void SetNcqAddress(const uint64_t submission_queue_base_address, const uint64_t completion_queue_base_address);
		uint16_t GetNcqDepth();
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;
		void HandleFreeSlotAvailableInCache(stream_id_type streamId) override;

	private:
		void FetchPendingRequests(stream_id_type streamId) override;
		uint16_t ncq_depth;
		/* A5.4 P4 NCQ-capacity fix: see InputStreamManagerSATA::queue_fetch_size_'s
		 * comment. FetchPendingRequests used ncq_depth as its own concurrency gate
		 * before this existed; it now uses this instead, matching
		 * InputStreamManagerNVMe's Queue_fetch_size exactly. */
		uint16_t queue_fetch_size_;
	};
}

#endif // !HOSTINTERFACESATA_H
