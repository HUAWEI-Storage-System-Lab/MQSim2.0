#ifndef HOSTINTERFACENVME_H
#define HOSTINTERFACENVME_H

#include <vector>
#include <deque>
#include <list>
#include <map>
#include <unordered_map>
#include <queue>
#include "../sim/SimEvent.h"
#include "HostInterfaceBase.h"
#include "UserRequest.h"
#include "Host_Interface_Defs.h"

namespace SSD_Components
{
class ZoneManager;
enum class HostInterfaceNVMe_EventType : int {
	DELAYED_REQUEST_READY = 100,
	WRITE_COMPLETION_COALESCING_TIMEOUT = 101
};

struct WriteCompletionTimerContext
{
	stream_id_type Stream_id;
	uint64_t Generation;
};

struct InputStreamNVMe : public InputStreamBase
{
public:
	InputStreamNVMe(
		IOFlowPriorityClass::Priority priority_class,
		LHA_type start_logical_sector_address,
		LHA_type end_logical_sector_address,
		uint64_t submission_queue_base_address,
		uint16_t submission_queue_size,
		uint64_t completion_queue_base_address,
		uint16_t completion_queue_size) 
		: InputStreamBase(),
		  Priority_class(priority_class),
		  Start_logical_sector_address(start_logical_sector_address),
		  End_logical_sector_address(end_logical_sector_address),
		  Submission_queue_base_address(submission_queue_base_address),
		  Submission_queue_size(submission_queue_size),
		  Completion_queue_base_address(completion_queue_base_address),
		  Completion_queue_size(completion_queue_size),
		  Submission_head(0),
		  Submission_head_informed_to_host(0),
		  Submission_tail(0),
		  Submission_backlog(0),
		  Completion_head(0),
		  Completion_tail(0),
		  Completion_phase(1),
		  Completion_queue_occupancy(0),
		  InProgressRequests(0),
		  DeferredFetchCount(0) {}
	~InputStreamNVMe();
	IOFlowPriorityClass::Priority Priority_class;
	LHA_type Start_logical_sector_address;
	LHA_type End_logical_sector_address;
	uint64_t Submission_queue_base_address;
	uint16_t Submission_queue_size;
	uint64_t Completion_queue_base_address;
	uint16_t Completion_queue_size;
	uint16_t Submission_head;
	uint16_t Submission_head_informed_to_host; //To avoide race condition, the submission head must not be informed to host until the request info of the head is successfully arrived
	uint16_t Submission_tail;
	/* Workload Completion Accounting Check.  FetchPendingRequests (and the
	 * catch-up branch inside SubmissionQueueTailPointerUpdate itself) used
	 * Submission_head != Submission_tail as a proxy for "this stream still has
	 * a doorbell-announced command that has not been fetched yet" -- the same
	 * sacrifice-one-slot circular-buffer convention as NVME_SQ_FULL, this time
	 * on the emptiness side: head and tail are both ring POSITIONS, wrapped
	 * modulo Submission_queue_size, so N blocked commands (cache backpressure
	 * via CanAcceptMoreUserIO) look identical to zero whenever N is a multiple
	 * of Submission_queue_size -- guaranteed at Submission_queue_size 1 (both
	 * are always 0), and reachable at any depth once enough fetches are
	 * deferred. Measured end to end at depth 1: a single command deferred by
	 * transient cache backpressure was never retried once the cache freed up,
	 * because head==tail==0 looked exactly like "nothing to fetch" -- the run
	 * reported "Simulation complete" at exit 0 having serviced only 73 of 93
	 * ever generated, with the rest permanently stuck. Submission_backlog is
	 * the explicit, never-wrapped count of doorbell-announced commands not yet
	 * fetched: incremented once per SubmissionQueueTailPointerUpdate call
	 * (every call announces exactly one newly-admitted host-side command),
	 * decremented once per successful fetch, in both the immediate path and
	 * FetchPendingRequests's catch-up path. Submission_head/Submission_tail
	 * are unchanged: they still address the submission-queue memory image and
	 * drive Submission_head_informed_to_host, a concern this fix does not
	 * touch. */
	unsigned int Submission_backlog;
	uint16_t Completion_head;
	uint16_t Completion_tail;
	uint16_t Completion_phase; // Phase Tag belongs to this completion queue.
	/* A5.4 P4 shared queue-capacity fix.  The old form, (Completion_tail+1) %
	 * Completion_queue_size == Completion_head, is the same sacrifice-one-slot
	 * circular-buffer convention as NVME_SQ_FULL, with the same degenerate case:
	 * at Completion_queue_size 1, Completion_head is always 0 (mod 1), so this was
	 * true from the very first completion -- genuinely empty was indistinguishable
	 * from genuinely full, and the device never informed the host of a single
	 * completion. Measured end to end: a depth-1 run reported "Simulation
	 * complete" at exit 0 with 0 of 20 generated requests serviced.
	 * Completion_queue_occupancy is the explicit count of entries posted
	 * (informHostRequestCompleted) and not yet acknowledged
	 * (CompletionQueueHeadPointerUpdate), independent of where head/tail sit --
	 * see those two functions' comments in HostInterfaceNVMe.cpp. Completion_head/
	 * Completion_tail/Completion_phase are unchanged: they still address the
	 * completion-queue memory image and the phase tag, a concern this fix does
	 * not touch. */
	uint16_t Completion_queue_occupancy;
	bool IsCompletionQueueFull() const
	{
		return Completion_queue_occupancy >= Completion_queue_size;
	}
	std::list<UserRequest *> Waiting_user_requests;		//The list of requests that have been fetch to the device queue and are getting serviced
	std::list<UserRequest *> Completed_user_requests;		//The list of requests that are completed but have not been informed to the host due to full CQ
	std::list<UserRequest *> Waiting_write_data_transfers; //The list of write requests that are waiting for data
	uint16_t InProgressRequests;							// the number of requests that are either being fetch from host or waiting in the device queue
	unsigned int DeferredFetchCount;						// requests deferred due to CanAcceptMoreUserIO false
};

class InputStreamManagerNVMe : public InputStreamManagerBase
{
public:
	InputStreamManagerNVMe(HostInterfaceBase *host_interface, uint16_t queue_fetch_szie);
	InputStreamManagerNVMe(HostInterfaceBase* host_interface, uint16_t queue_fetch_szie, bool fdpEnabled);
	unsigned int Queue_fetch_size;
	stream_id_type CreateNewStream(
		IOFlowPriorityClass::Priority priority_class,
		LHA_type start_logical_sector_address,
		LHA_type end_logical_sector_address,
		uint64_t submission_queue_base_address,
		uint16_t submission_queue_size,
		uint64_t completion_queue_base_address,
		uint16_t completion_queue_size);
	void SubmissionQueueTailPointerUpdate(stream_id_type stream_id, uint16_t tail_pointer_value);
	void CompletionQueueHeadPointerUpdate(stream_id_type stream_id, uint16_t head_pointer_value);
	void HandleNewArrivedRequest(UserRequest *request);
	void HandleArrivedWriteData(UserRequest *request);
	void HandleServicedRequest(UserRequest *request);
	void CompleteRequestToHost(UserRequest *request);
	uint16_t GetSubmissionQueueDepth(stream_id_type stream_id);
	uint16_t GetCompletionQueueDepth(stream_id_type stream_id);
	IOFlowPriorityClass::Priority GetPriorityClass(stream_id_type stream_id);
	bool HasPendingStream();
	stream_id_type GetNextPendingStream();
	void RemoveNextPendingStream();
	void AddPendingStream(stream_id_type);

private:
	void segmentUserRequest(UserRequest *user_request);
	void informHostRequestCompleted(stream_id_type stream_id, UserRequest *request);
	bool fdpEnabled_;
	std::queue<stream_id_type> pendingHostRequests_;//Used for shared cache scenario
};

class RequestFetchUnitNVMe : public RequestFetchUnitBase
{
public:
	RequestFetchUnitNVMe(HostInterfaceBase *host_interface);
	void FetchNextRequest(stream_id_type stream_id);
	void FetchWriteData(UserRequest *request);
	void SendReadData(UserRequest *request);
	void SendCompletionQueueElement(UserRequest *request, uint16_t sq_head_value);
	void ProcessPcieWriteMessage(uint64_t, void *, unsigned int);
	void ProcessPcieReadMessage(uint64_t, void *, unsigned int);

	// Number of reads this unit has issued and not yet consumed.  Exposed so a
	// test can assert the table drains; production code never branches on it.
	size_t PendingPcieReadCount() const { return pending_pcie_reads_.size(); }

private:
	// Several reads are outstanding at once, and their completions arrive in
	// whatever order the fabric delivers them.  A completion is matched to the
	// read that asked for it by the host address it carries - the same address
	// this unit put on the request - so arrival order is irrelevant.  Taking the
	// front of a FIFO instead paired a completion with somebody else's read, and
	// popped an empty list outright when a completion was delivered to a device
	// that had issued no read at all.
	std::unordered_map<uint64_t, DMAReqItem *> pending_pcie_reads_;
	void registerPendingRead(uint64_t address, DMA_Req_Type type, void *object);
};

class HostInterfaceNVMe : public HostInterfaceBase
{
	friend class InputStreamManagerNVMe;
	friend class RequestFetchUnitNVMe;

public:
	HostInterfaceNVMe(
		const sim_object_id_type &id,
		LHA_type max_logical_sector_address,
		uint16_t submission_queue_depth,
		uint16_t completion_queue_depth,
		unsigned int no_of_input_streams,
		uint16_t queue_fetch_size,
		unsigned int sectors_per_page,
		DataCacheManagerBase *cache,
		bool fdpEnabled,
		sim_time_type request_processing_delay_ns = 0,
		sim_time_type write_completion_coalescing_delay_ns = 0,
		uint16_t write_completion_coalescing_threshold = 0,
		uint16_t write_completion_coalescing_min_in_flight = 2);
	stream_id_type CreateNewStream(
		IOFlowPriorityClass::Priority priority_class,
		LHA_type start_logical_sector_address,
		LHA_type end_logical_sector_address,
		uint64_t submission_queue_base_address,
		uint64_t completion_queue_base_address);
	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent *) override;
	uint16_t GetSubmissionQueueDepth();
	uint16_t GetCompletionQueueDepth();
	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter) override;
	void HandleFreeSlotAvailableInCache(stream_id_type streamId) override;
	bool ShouldDeleteUserRequestAfterCompletion(UserRequest* request) override { return !request->IsLongLivedRequest; }
	bool ShouldCoalesceWriteCompletion(stream_id_type stream_id, unsigned int in_flight_before_completion) const override;
	void EnqueueWriteCompletion(stream_id_type stream_id, UserRequest *request) override;

	// P2: optional observer. When set, every user write/read that flows through
	// segmentUserRequest() is forwarded to the manager so the ZNS subsystem can
	// track zone state and counters. Lifetime-owned by SSDDevice; we just
	// borrow the pointer.
	void SetZoneManager(ZoneManager* zm) noexcept { zone_manager_ = zm; }
	ZoneManager* GetZoneManager() const noexcept { return zone_manager_; }

private:
	void FetchPendingRequests(stream_id_type streamId) override;
	void FlushWriteCompletions(stream_id_type stream_id);
	uint16_t submission_queue_depth, completion_queue_depth;
	/* CONFIGURED stream-id capacity: how many distinct stream ids this interface
	 * may be asked about, fixed before any stream registers because the per-stream
	 * vectors below are sized from it.  It is NOT the number of streams that exist.
	 * For the number that exist, ask the stream manager -- see RegisteredStreamCount. */
	/* No live reader remains -- the one real consumer was the
	 * round-robin fairness logic further down this file, now fully
	 * commented out (Submission_backlog-based accounting replaced it).
	 * Kept, not removed, [[maybe_unused]] rather than deleted: the
	 * comment above already distinguishes this from RegisteredStreamCount()
	 * deliberately, and the constructor still needs the identically-named
	 * PARAMETER (not this member) to size pending_write_completions_ and
	 * friends, so this field's own storage is not accidentally load-bearing
	 * for anything either way. */
	[[maybe_unused]] unsigned int no_of_input_streams;
	/* The streams that are actually REGISTERED, derived from the stream manager that
	 * owns them, so no second copy of the count exists and the two cannot drift.
	 * Every loop that iterates or indexes `input_streams` must use this: a backend
	 * SSD behind a DPU registers one stream whatever its configured capacity, and
	 * iterating the capacity walked past the end of the vector. */
	unsigned int RegisteredStreamCount() const
	{
		return input_stream_manager == nullptr ? 0u
			: (unsigned int)input_stream_manager->GetInputStreamCount();
	}
	// See no_of_input_streams's own comment -- same situation.
	[[maybe_unused]] stream_id_type nextStreamForRoundRobin_;
	sim_time_type write_completion_coalescing_delay_ns_;
	uint16_t write_completion_coalescing_threshold_;
	uint16_t write_completion_coalescing_min_in_flight_;
	std::vector<std::deque<UserRequest *> > pending_write_completions_;
	std::vector<bool> write_completion_timer_armed_;
	std::vector<uint64_t> write_completion_timer_generation_;
	ZoneManager* zone_manager_ = nullptr;
};
} // namespace SSD_Components

#endif // !HOSTINTERFACE_NVME_H
