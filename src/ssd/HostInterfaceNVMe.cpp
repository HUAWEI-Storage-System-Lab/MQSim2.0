#include <stdexcept>
#include <cstdint>
#include <cstring>
#include "../sim/Engine.h"
#include "HostInterfaceNVMe.h"
#include "../communication/CommunicationDefinitions.h"
#include "HostInterfaceBase.h"
#include "DataCacheManagerBase.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "ZoneManager.h"

namespace SSD_Components
{
InputStreamNVMe::~InputStreamNVMe()
{
	for (auto &user_request : Waiting_user_requests)
		delete user_request;
	for (auto &user_request : Completed_user_requests)
		delete user_request;
}

InputStreamManagerNVMe::InputStreamManagerNVMe(
	HostInterfaceBase *host_interface,
	uint16_t queue_fetch_szie)
	: InputStreamManagerBase(host_interface), 
	  Queue_fetch_size(queue_fetch_szie),
	  fdpEnabled_(false)
{
}

InputStreamManagerNVMe::InputStreamManagerNVMe(
	HostInterfaceBase* host_interface,
	uint16_t queue_fetch_szie,
	bool fdpEnabled)
	: InputStreamManagerBase(host_interface),
	  Queue_fetch_size(queue_fetch_szie),
	  fdpEnabled_(fdpEnabled)
{
}


stream_id_type InputStreamManagerNVMe::CreateNewStream(IOFlowPriorityClass::Priority priority_class,
															LHA_type start_logical_sector_address,
															LHA_type end_logical_sector_address,
															uint64_t submission_queue_base_address,
															uint16_t submission_queue_size,
															uint64_t completion_queue_base_address,
															uint16_t completion_queue_size)
{
	if (end_logical_sector_address < start_logical_sector_address)
	{
		PRINT_ERROR("Error in allocating address range to a stream in host interface: the start address should be smaller than the end address.")
	}
	InputStreamNVMe *input_stream = new InputStreamNVMe(priority_class,
														start_logical_sector_address,
														end_logical_sector_address,
														submission_queue_base_address,
														submission_queue_size,
														completion_queue_base_address,
														completion_queue_size);
	this->input_streams.push_back(input_stream);

	return (stream_id_type)(this->input_streams.size() - 1);
}

inline void InputStreamManagerNVMe::SubmissionQueueTailPointerUpdate(stream_id_type stream_id, uint16_t tail_pointer_value)
{
	((InputStreamNVMe *)input_streams[stream_id])->Submission_tail = tail_pointer_value;
	/* Workload Completion Accounting Check: this call is the device-side
	 * receipt of exactly one newly-admitted host-side command -- see
	 * Submission_backlog's declaration (HostInterfaceNVMe.h). Incremented here
	 * unconditionally, before the fetch-or-defer decision below, so a
	 * cache-backpressure deferral still leaves the backlog accurately
	 * reflecting one unfetched command. */
	((InputStreamNVMe *)input_streams[stream_id])->Submission_backlog++;

	if (((InputStreamNVMe *)input_streams[stream_id])->InProgressRequests < Queue_fetch_size
		&& host_interface->CanAcceptMoreUserIO())
	{
			host_interface->request_fetch_unit->FetchNextRequest(stream_id);
			((InputStreamNVMe *)input_streams[stream_id])->InProgressRequests++;
			((InputStreamNVMe *)input_streams[stream_id])->Submission_backlog--;
			((InputStreamNVMe *)input_streams[stream_id])->Submission_head++; //Update submission queue head after starting fetch request
			if (((InputStreamNVMe *)input_streams[stream_id])->Submission_head == ((InputStreamNVMe *)input_streams[stream_id])->Submission_queue_size)
			{ //Circular queue implementation
				((InputStreamNVMe *)input_streams[stream_id])->Submission_head = 0;
			}
	}
	else
	{
		AddPendingStream(stream_id);
	}
}

inline void InputStreamManagerNVMe::CompletionQueueHeadPointerUpdate(stream_id_type stream_id, uint16_t head_pointer_value)
{
	InputStreamNVMe *stream = static_cast<InputStreamNVMe *>(input_streams[stream_id]);
	stream->Completion_head = head_pointer_value;
	/* A5.4 P4 shared queue-capacity fix: this doorbell write is the device-side
	 * receipt of exactly one IOFlowBase::nVMeUpdateAndSubmitCompletionQueueTail
	 * call, the sole producer of a completion-queue-head write, which always
	 * advances by exactly one. So this is exactly one newly-acknowledged,
	 * newly-freed entry -- see Completion_queue_occupancy's declaration
	 * (HostInterfaceNVMe.h) for why this replaces head/tail arithmetic for the
	 * full/empty distinction. The drain loop below, each time it fires,
	 * re-increments this from informHostRequestCompleted. */
	stream->Completion_queue_occupancy--;

	// A doorbell may release several slots, or repeat the current head.
	// Drain pending CQEs in order, stopping before the ring becomes full.
	while (!stream->Completed_user_requests.empty() && !stream->IsCompletionQueueFull())
	{
		UserRequest *request = stream->Completed_user_requests.front();
		stream->Completed_user_requests.pop_front();
		informHostRequestCompleted(stream_id, request);
		if (host_interface->ShouldDeleteUserRequestAfterCompletion(request)) {
			DELETE_REQUEST_NVME(request);
		}
	}
}

inline void InputStreamManagerNVMe::HandleNewArrivedRequest(UserRequest *request)
{
	((InputStreamNVMe *)input_streams[request->streamId])->Submission_head_informed_to_host++;
	if (((InputStreamNVMe *)input_streams[request->streamId])->Submission_head_informed_to_host == ((InputStreamNVMe *)input_streams[request->streamId])->Submission_queue_size)
	{ //Circular queue implementation
		((InputStreamNVMe *)input_streams[request->streamId])->Submission_head_informed_to_host = 0;
	}
	if (request->type == UserRequestType::READ || request->type == UserRequestType::TRIM)
	{
		/* A TRIM follows the read path here only because neither fetches data from the host. It
		 * is NOT counted as a read: it moves no data and would inflate the stream's read
		 * statistics. The per-LPA entries segmentUserRequest builds are turned into mapping
		 * invalidations by DataCacheManagerBase, not into flash reads. */
		((InputStreamNVMe *)input_streams[request->streamId])->Waiting_user_requests.push_back(request);
		if (request->type == UserRequestType::READ)
			((InputStreamNVMe *)input_streams[request->streamId])->STAT_number_of_read_requests++;
		if (host_interface->HasDeviceLevelCacheManager()) {
			segmentUserRequest(request);
		}

		host_interface->broadcastUserRequestArrivalSignal(request);
	}
	else
	{ //This is a write request
		((InputStreamNVMe *)input_streams[request->streamId])->Waiting_user_requests.push_back(request);
		((InputStreamNVMe *)input_streams[request->streamId])->STAT_number_of_write_requests++;
		host_interface->request_fetch_unit->FetchWriteData(request);
	}
}

inline void InputStreamManagerNVMe::HandleArrivedWriteData(UserRequest *request)
{
	if (host_interface->HasDeviceLevelCacheManager()) {
		segmentUserRequest(request);
	}
	host_interface->broadcastUserRequestArrivalSignal(request);
}

inline void InputStreamManagerNVMe::HandleServicedRequest(UserRequest *request)
{
	stream_id_type stream_id = request->streamId;
	InputStreamNVMe *stream = (InputStreamNVMe *)input_streams[stream_id];
	unsigned int in_flight_before_completion = stream->InProgressRequests;
	((InputStreamNVMe *)input_streams[request->streamId])->Waiting_user_requests.remove(request);
	stream->InProgressRequests--;

	DEBUG("** Host Interface: Request #" << request->ID << " from stream #" << request->streamId << " is finished")

	//If this is a read request, then the read data should be written to host memory
	if (request->type == UserRequestType::READ)
	{
		host_interface->request_fetch_unit->SendReadData(request);
	}

	// Try to fetch pending requests (from this or other streams). Uses round-robin for fairness.
	host_interface->FetchPendingRequests(request->streamId);

	if (request->type == UserRequestType::WRITE
		&& host_interface->ShouldCoalesceWriteCompletion(stream_id, in_flight_before_completion))
	{
		host_interface->EnqueueWriteCompletion(stream_id, request);
		return;
	}

	CompleteRequestToHost(request);
}

void InputStreamManagerNVMe::CompleteRequestToHost(UserRequest *request)
{
	stream_id_type stream_id = request->streamId;

	InputStreamNVMe *stream = static_cast<InputStreamNVMe *>(input_streams[stream_id]);
	if (stream->IsCompletionQueueFull())
	{
		stream->Completed_user_requests.push_back(request);
		return;
	}

	informHostRequestCompleted(stream_id, request); //Completion queue is not full, so the device can DMA the completion queue entry to the host
	if (host_interface->ShouldDeleteUserRequestAfterCompletion(request)) {
		DELETE_REQUEST_NVME(request);
	}
}

uint16_t InputStreamManagerNVMe::GetSubmissionQueueDepth(stream_id_type stream_id)
{
	return ((InputStreamNVMe *)this->input_streams[stream_id])->Submission_queue_size;
}

uint16_t InputStreamManagerNVMe::GetCompletionQueueDepth(stream_id_type stream_id)
{
	return ((InputStreamNVMe *)this->input_streams[stream_id])->Completion_queue_size;
}

IOFlowPriorityClass::Priority InputStreamManagerNVMe::GetPriorityClass(stream_id_type stream_id)
{
	return ((InputStreamNVMe *)this->input_streams[stream_id])->Priority_class;
}

inline void InputStreamManagerNVMe::informHostRequestCompleted(stream_id_type stream_id, UserRequest *request)
{
	/* A5.6 P6-3/P6-4.  The one point every completed PHYSICAL command -- split
	 * child or not -- passes through exactly once, mirroring
	 * HandleNewArrivedRequest's equally singular submission-side count. Bytes
	 * come from request->sizeInByte, the device's own decode of the command
	 * (see HandleNewArrivedRequest's comment), not the host's LBA_count. */
	if (request->type == UserRequestType::READ) {
		((InputStreamNVMe *)input_streams[stream_id])->STAT_number_of_read_requests_completed++;
		((InputStreamNVMe *)input_streams[stream_id])->STAT_bytes_serviced_read += request->sizeInByte;
	} else if (request->type == UserRequestType::WRITE) {
		((InputStreamNVMe *)input_streams[stream_id])->STAT_number_of_write_requests_completed++;
		((InputStreamNVMe *)input_streams[stream_id])->STAT_bytes_serviced_write += request->sizeInByte;
	}
	((RequestFetchUnitNVMe *)host_interface->request_fetch_unit)->SendCompletionQueueElement(request, ((InputStreamNVMe *)input_streams[stream_id])->Submission_head_informed_to_host);
	/* A5.4 P4 shared queue-capacity fix: one more entry the device has actually
	 * posted and the host has not yet acknowledged -- see
	 * Completion_queue_occupancy's declaration (HostInterfaceNVMe.h). */
	((InputStreamNVMe *)input_streams[stream_id])->Completion_queue_occupancy++;
	((InputStreamNVMe *)input_streams[stream_id])->Completion_tail++; //Next free slot in the completion queue
	//Circular queue implementation
	if (((InputStreamNVMe *)input_streams[stream_id])->Completion_tail == ((InputStreamNVMe *)input_streams[stream_id])->Completion_queue_size)
	{
		((InputStreamNVMe *)input_streams[stream_id])->Completion_tail = 0;
		((InputStreamNVMe *)input_streams[stream_id])->Completion_phase ^= 1;
	}
}

void InputStreamManagerNVMe::segmentUserRequest(UserRequest *user_request)
{
	LHA_type lsa = user_request->Start_LBA;
	unsigned int req_size = user_request->sizeInSectors;

	InputStreamNVMe* stream = (InputStreamNVMe *)input_streams[user_request->streamId];
	const LHA_type stream_start = stream->Start_logical_sector_address;
	const LHA_type stream_end = stream->End_logical_sector_address;

	ZoneManager* zm = nullptr;
	if (auto* nvme_hi = dynamic_cast<HostInterfaceNVMe*>(host_interface))
	{
		zm = nvme_hi->GetZoneManager();
	}
	/* ZNS GLOBAL ADDRESS CORRECTNESS (Option A, approved repair).
	 *
	 * ZNS zone identity has exactly one correct representation: the device's
	 * single global LBA/LPA space, because FlashBlockManagerZNS::getAddressFromLPA
	 * and AddressMappingUnitZNS::AllocateAddressPreconditioning/AssignPpaAndDispatch
	 * all recover a write's zone with the SAME formula, zone_id = lpa / zone_size_pages
	 * -- a formula that is only correct when lpa already carries the device's one
	 * true global offset. The rebase-to-stream-zero below (kept, unmodified, for
	 * every non-ZNS configuration, where each stream's logical window genuinely is
	 * independent) was being applied uniformly to ZNS streams too, stripping exactly
	 * the global offset those three functions need. One stream whose own window
	 * happened to start at global zone 0 saw no symptom (subtracting 0 is a no-op);
	 * every other stream -- including a lone stream at a nonzero starting zone,
	 * with no second stream involved at all -- collapsed onto the wrong physical
	 * block. Demonstrated directly: two streams at zones 0 and 1 landed on the
	 * identical physical page; a single stream at zone 12, preconditioned then
	 * live-written, overwrote its own preconditioned page because both mechanisms
	 * independently zeroed the same stream-relative offset.
	 *
	 * ZNS is therefore made exempt from the rebase: internal_lsa IS the global lsa,
	 * so the LPA handed downstream already carries the zone-id information those
	 * three functions require, with no change needed in any of them. */
	const bool is_zns = (zm != nullptr);

	if (is_zns)
	{
		/* Validate the WHOLE request -- both ends -- BEFORE letting the
		 * ZoneManager hook below (or anything past it) mutate any state.
		 * Outside this stream's configured zone range is a host protocol
		 * violation and is refused, not silently remapped into another
		 * stream's zones, which is what the non-ZNS wrap just below does
		 * (and must keep doing, for non-ZNS, unchanged). */
		const LHA_type last_lba = lsa + (req_size == 0 ? 0 : req_size - 1);
		if (lsa < stream_start || lsa > stream_end || last_lba > stream_end)
		{
			PRINT_ERROR("ZNS stream " << user_request->streamId << ": a "
				<< (user_request->type == UserRequestType::WRITE ? "WRITE" :
					(user_request->type == UserRequestType::READ ? "READ" : "TRIM"))
				<< " spanning LBA [" << lsa << ", " << last_lba << "] is outside "
				<< "this stream's allowed zone range [" << stream_start << ", "
				<< stream_end << "]. This is a host protocol violation and is "
				<< "refused, not silently remapped into another stream's zones.")
		}
	}

	// P2 hook: forward the (LBA, size, direction) tuple to the ZoneManager so
	// it can update per-zone state. The manager is optional (only present when
	// BlockAllocationSchemeType == ZNS). For ZNS the range check just above has
	// already run, so this always sees an in-range global LBA; for non-ZNS the
	// wrap-remap inside the loop below is what the host-visible LBA is
	// re-derived from, unchanged -- we observe the *original* host-issued LBA
	// here, before that remap, because that is what NVMe ZNS hosts care about.
	if (zm != nullptr)
	{
		if (user_request->type == UserRequestType::WRITE)
		{
			/* ZNS NATIVE-WRITE ADMISSION (write-pointer enforcement repair).
			 *
			 * This is the one authoritative admission decision for a native ZNS
			 * write, and it must run -- and must be the thing that decides
			 * whether any flash transaction below gets built -- before the
			 * per-chunk transaction-construction loop. Before this fix,
			 * ZoneManager::OnUserWrite was called here directly: it correctly
			 * detected a sequential or capacity violation and incremented a
			 * counter, but returned void, and nothing here looked at that
			 * outcome -- the transaction-construction loop ran regardless, so
			 * an illegal write still reached AddressMappingUnitZNS::
			 * AssignPpaAndDispatch and FlashBlockManagerZNS::
			 * AllocateBlockPageUserWrite, which has no validation of its own
			 * and physically programs whatever address it is given. Confirmed
			 * directly: a write behind the write pointer, and a write into a
			 * zone's unmapped padding tail, both completed on real flash, the
			 * second one landing on a different, already-live zone's physical
			 * block (see the write-pointer audit report).
			 *
			 * AdmitAndCommitNativeUserWrite replaces that call for WRITE only
			 * (OnUserRead below is unchanged; AdmitAndCommitNativeUserWrite only
			 * exists for writes, since only writes construct flash-bound
			 * program transactions from this function). It validates the WHOLE
			 * request atomically -- a request legal for its first 12 pages and
			 * illegal for its last 4 is rejected whole, not partially admitted
			 * -- before mutating any write pointer, and only mutates (advances
			 * the WP, performs any zone-state transition) once the whole
			 * request is confirmed legal. A rejected request's control flow
			 * never reaches the transaction-construction loop below: PRINT_ERROR
			 * exits the process immediately, so no transaction is ever built for
			 * it and no completion, successful or otherwise, is ever reported --
			 * matching this project's existing convention for a ZNS protocol
			 * violation (the out-of-range check just above, and the read-side
			 * write-pointer check in AssignPpaAndDispatch, both already do this;
			 * no soft NVMe status-field completion mechanism exists anywhere in
			 * this codebase to prefer instead).
			 *
			 * AssignPpaAndDispatch's WRITE branch is deliberately left with no
			 * write-pointer check of its own: by the time a transaction reaches
			 * it, this admission has already run and may have already advanced
			 * the WP for this very request, so a second, equality-to-WP check
			 * there would see state this call itself just changed and misfire.
			 *
			 * Zone_Mgmt_Script WRITE ops (IOFlowZNS::replayZnsScript) do not go
			 * through this function at all -- they call ZoneManager::OnUserWrite
			 * directly and never construct a flash transaction -- so they are
			 * unaffected by this change, exactly as required. */
			const ZoneManager::ZoneWriteAdmission admission =
				zm->AdmitAndCommitNativeUserWrite(user_request->streamId, lsa, req_size);
			if (!admission.admitted)
			{
				switch (admission.violation)
				{
				case ZoneManager::ZoneWriteViolationKind::OUT_OF_NAMESPACE:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE at LBA " << lsa
						<< " resolves to zone " << admission.zone_id << ", which does not exist on "
						<< "this device's configured namespace. Rejected before any write pointer was "
						<< "advanced or any flash transaction was built.")
					break;
				case ZoneManager::ZoneWriteViolationKind::NOT_WRITABLE:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE to zone "
						<< admission.zone_id << " at offset " << admission.offset_in_zone << " is "
						<< "rejected -- invalid zone state: the zone is not currently writable. "
						<< "Rejected before any write pointer was advanced or any flash transaction "
						<< "was built.")
					break;
				case ZoneManager::ZoneWriteViolationKind::SEQUENTIAL_MISALIGNED:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE to zone "
						<< admission.zone_id << " at offset " << admission.offset_in_zone
						<< " is rejected -- sequential-write violation: the zone's write pointer is "
						<< "at " << admission.write_pointer << ", not " << admission.offset_in_zone
						<< ". The entire request is rejected; nothing is physically programmed.")
					break;
				case ZoneManager::ZoneWriteViolationKind::CAPACITY_EXCEEDED:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE to zone "
						<< admission.zone_id << " at offset " << admission.offset_in_zone << " of "
						<< admission.request_chunk << " sectors is rejected -- zone-capacity/boundary "
						<< "violation: it would extend past this zone's capacity of "
						<< admission.zone_capacity << " sectors (this includes any unmapped padding "
						<< "tail between zone capacity and zone size). The entire request is rejected; "
						<< "nothing is physically programmed.")
					break;
				case ZoneManager::ZoneWriteViolationKind::RESOURCE_LIMIT:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE to zone "
						<< admission.zone_id << " is rejected -- resource-limit rejection: opening or "
						<< "activating this zone would exceed the device's configured MAR/MOR limit. "
						<< "Nothing is physically programmed.")
					break;
				case ZoneManager::ZoneWriteViolationKind::CROSSES_ZONE_BOUNDARY:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE starting at zone "
						<< admission.zone_id << " offset " << admission.offset_in_zone << " spans "
						<< admission.request_chunk << " sectors and crosses into a different zone -- "
						<< "a single WRITE command may never span a zone boundary. The entire request "
						<< "is rejected, before any zone's state was touched; nothing is physically "
						<< "programmed.")
					break;
				default:
					PRINT_ERROR("ZNS stream " << user_request->streamId << ": a WRITE to zone "
						<< admission.zone_id << " was rejected by zone admission.")
					break;
				}
			}
		}
		else
		{
			zm->OnUserRead(user_request->streamId, lsa, req_size);
		}
	}

	page_status_type access_status_bitmap = 0;
	unsigned int handled_sectors_count = 0;
	unsigned int transaction_size = 0;
	while (handled_sectors_count < req_size)
	{
		LHA_type internal_lsa;
		if (is_zns)
		{
			//GLOBAL: the device's one true zone-identity coordinate, preserved end to end.
			//Already range-checked, as a whole request, above the loop.
			internal_lsa = lsa;
		}
		else
		{
			//Check if LSA is in the correct range allocted to the stream
			if (lsa < stream_start || lsa > stream_end)
			{
				lsa = stream_start + (lsa % (stream_end - stream_start));
			}
			internal_lsa = lsa - stream_start; //For each flow, all lsa's should be translated into a range starting from zero
		}

		transaction_size = host_interface->GetSectorsPerPage() - (unsigned int)(lsa % host_interface->GetSectorsPerPage());
		if (handled_sectors_count + transaction_size >= req_size)
		{
			transaction_size = req_size - handled_sectors_count;
		}
		LPA_type lpa = internal_lsa / host_interface->GetSectorsPerPage();

		page_status_type temp = ~(0xffffffffffffffff << (int)transaction_size);
		access_status_bitmap = temp << (int)(internal_lsa % host_interface->GetSectorsPerPage());

		if (user_request->type == UserRequestType::READ || user_request->type == UserRequestType::TRIM)
		{
			auto *transaction = new NVMTransactionFlashRD(
				Transaction_Source_Type::USERIO,
				user_request->streamId,
				transaction_size * SECTOR_SIZE_IN_BYTE,
				lpa,
				NO_PPA,
				user_request,
				user_request->priorityClass,
				0,
				access_status_bitmap,
				CurrentTimeStamp);
			user_request->transactionList.push_back(transaction);
			input_streams[user_request->streamId]->STAT_number_of_read_transactions++;
		}
		else
		{ //user_request->Type == UserRequestType::WRITE
			NVMTransactionFlashWR* transaction;
			if (fdpEnabled_)
			{
				transaction = new NVMTransactionFlashWR(
					Transaction_Source_Type::USERIO,
					user_request->streamId,
					transaction_size * SECTOR_SIZE_IN_BYTE,
					lpa,
					user_request,
					user_request->priorityClass,
					user_request->fdpPlacementIdentifier,
					0,
					nullptr,
					access_status_bitmap,
					CurrentTimeStamp);
			}
			else
			{
				transaction = new NVMTransactionFlashWR(
					Transaction_Source_Type::USERIO,
					user_request->streamId,
					transaction_size * SECTOR_SIZE_IN_BYTE,
					lpa,
					user_request,
					user_request->priorityClass,
					*FDPPlacementIdentifierType::Null(),
					0,
					access_status_bitmap,
					CurrentTimeStamp);
			}
			user_request->transactionList.push_back(transaction);
			input_streams[user_request->streamId]->STAT_number_of_write_transactions++;
		}

		lsa = lsa + transaction_size;
		handled_sectors_count += transaction_size;
	}
}

bool InputStreamManagerNVMe::HasPendingStream()
{
	return pendingHostRequests_.size() > 0;
}

void InputStreamManagerNVMe::AddPendingStream(stream_id_type streamId)
{
	pendingHostRequests_.push(streamId);
}

stream_id_type InputStreamManagerNVMe::GetNextPendingStream()
{
	return pendingHostRequests_.front();
}

void InputStreamManagerNVMe::RemoveNextPendingStream()
{
	return pendingHostRequests_.pop();
}

RequestFetchUnitNVMe::RequestFetchUnitNVMe(HostInterfaceBase *host_interface) : RequestFetchUnitBase(host_interface) {}

namespace {
stream_id_type ResolveDoorbellStreamIndex(InputStreamManagerNVMe* mgr, stream_id_type register_stream_id)
{
	if (mgr->GetInputStreamCount() == 1)
		return 0;
	return register_stream_id;
}
} // namespace

void RequestFetchUnitNVMe::ProcessPcieWriteMessage(uint64_t address, void *payload, unsigned int)
{
	InputStreamManagerNVMe *mgr = static_cast<InputStreamManagerNVMe *>(host_interface->input_stream_manager);
	uint64_t val = (uint64_t)payload;

	/* Decode the doorbell instead of matching one of eighteen tabulated
	 * addresses.  The accepted set is identical for queues 1..8 -- same
	 * addresses, same queue identity, same submission/completion split -- and
	 * now continues past 8 for as many queues as are actually registered.
	 *
	 * Queue 0 is the admin queue.  It had no case in the table either, so it
	 * fell through to the same throw; it is rejected explicitly here. */
	uint16_t queue_id = 0;
	bool is_submission = false;
	if (!TryDecodeNVMeDoorbell(address, queue_id, is_submission) || queue_id == NVME_ADMIN_QUEUE_ID) {
		throw std::invalid_argument("Unknown register is written!");
	}

	/* A decodable doorbell is not necessarily an allocated one.  The queue maps
	 * to stream id q-1; ResolveDoorbellStreamIndex keeps T1's rule that a device
	 * with exactly one registered stream answers every doorbell on stream 0. */
	const stream_id_type stream_id =
		ResolveDoorbellStreamIndex(mgr, (stream_id_type)QUEUE_ID_TO_FLOW_ID(queue_id));
	if (stream_id >= mgr->GetInputStreamCount()) {
		throw std::invalid_argument("Doorbell written for NVMe I/O queue "
			+ std::to_string(queue_id) + ", which this host interface has not registered.");
	}

	if (is_submission) {
		mgr->SubmissionQueueTailPointerUpdate(stream_id, (uint16_t)val);
	} else {
		mgr->CompletionQueueHeadPointerUpdate(stream_id, (uint16_t)val);
	}
}

void RequestFetchUnitNVMe::ProcessPcieReadMessage(uint64_t address, void *payload, unsigned int payload_size)
{
	InputStreamManagerNVMe *mgr = static_cast<InputStreamManagerNVMe *>(host_interface->input_stream_manager);
	auto pending = pending_pcie_reads_.find(address);
	if (pending == pending_pcie_reads_.end()) {
		throw std::invalid_argument("RequestFetchUnitNVMe: PCIe read completion for host address "
			+ std::to_string(address) + " has no outstanding read on this device.");
	}
	DMAReqItem *dma_req_item = pending->second;
	pending_pcie_reads_.erase(pending);

	switch (dma_req_item->Type)
	{
	case DMA_Req_Type::REQUEST_INFO:
	{
		UserRequest *new_request = new UserRequest;
		new_request->ioCommandInfo = payload;
		new_request->streamId = (stream_id_type)((uint64_t)(dma_req_item->object));
		new_request->priorityClass = mgr->GetPriorityClass(new_request->streamId);
		new_request->statInitiationTime = Simulator->Time();
		SubmissionQueueEntry *sqe = (SubmissionQueueEntry *)payload;
		new_request->backendTargetSsdId = sqe->Command_specific[3];
		switch (sqe->Opcode)
		{
		case NVME_READ_OPCODE:
			new_request->type = UserRequestType::READ;
			new_request->Start_LBA = ((LHA_type)sqe->Command_specific[1]) << 32 | (LHA_type)sqe->Command_specific[0]; //Command Dword 10 and Command Dword 11
			new_request->sizeInSectors = sqe->Command_specific[2] & (LHA_type)(0x0000ffff);
			new_request->sizeInByte = new_request->sizeInSectors * SECTOR_SIZE_IN_BYTE;
			break;
		case NVME_DSM_OPCODE:
			/* Deallocate a single contiguous range. Same dword layout as a read; no data phase,
			 * hence sizeInByte 0. The spec's range list is not modelled -- see
			 * Host_Interface_Defs.h. */
			new_request->type = UserRequestType::TRIM;
			new_request->Start_LBA = ((LHA_type)sqe->Command_specific[1]) << 32 | (LHA_type)sqe->Command_specific[0];
			new_request->sizeInSectors = sqe->Command_specific[2] & (LHA_type)(0x0000ffff);
			new_request->sizeInByte = 0;
			/* RANGE CHECK, for deallocate only. Reads and writes are not bounds-checked on this
			 * path and that is pre-existing behaviour left alone; but a read past the end of the
			 * namespace merely returns something uninteresting, whereas a deallocate past the end
			 * would invalidate pages the host never named. The asymmetry is deliberate.
			 * The addition cannot overflow: sizeInSectors is masked to 16 bits. */
			if (new_request->sizeInSectors == 0
				|| new_request->Start_LBA + new_request->sizeInSectors - 1
				   > host_interface->GetMaxLogicalSectorAddress()) {
				PRINT_ERROR("NVMe deallocate (TRIM) names sectors outside the namespace: start "
					<< new_request->Start_LBA << ", count " << new_request->sizeInSectors
					<< ", last addressable " << host_interface->GetMaxLogicalSectorAddress())
			}
			break;
		case NVME_WRITE_OPCODE:
			new_request->type = UserRequestType::WRITE;
			new_request->Start_LBA = ((LHA_type)sqe->Command_specific[1]) << 32 | (LHA_type)sqe->Command_specific[0]; //Command Dword 10 and Command Dword 11
			new_request->sizeInSectors = sqe->Command_specific[2] & (LHA_type)(0x0000ffff);
			new_request->sizeInByte = new_request->sizeInSectors * SECTOR_SIZE_IN_BYTE;
			new_request->fdpPlacementIdentifier.reclaimGroupIdentifier = sqe->Command_specific[4];
			new_request->fdpPlacementIdentifier.placementHandle = sqe->Command_specific[5];
			break;
		default:
			throw std::invalid_argument("NVMe command is not supported!");
		}
		sim_time_type processingDelayNS = host_interface->GetRequestProcessingDelayNs(new_request->type);
		if (processingDelayNS > 0) {
			Simulator->RegisterSimEvent(Simulator->Time() + processingDelayNS, host_interface, new_request, static_cast<int>(HostInterfaceNVMe_EventType::DELAYED_REQUEST_READY));
		} else {
			mgr->HandleNewArrivedRequest(new_request);
		}
		break;
	}
	case DMA_Req_Type::WRITE_DATA:
	{
		UserRequest* write_request = (UserRequest*)dma_req_item->object;
		const unsigned int copySize = write_request->sizeInByte > 0 ? write_request->sizeInByte : payload_size;
		if (copySize > 0) {
			if (write_request->data == nullptr) {
				write_request->data = new char[copySize];
			}
			if (payload != nullptr) {
				std::memcpy(write_request->data, payload, copySize);
			}
		}
		mgr->HandleArrivedWriteData(write_request);
		break;
	}
	default:
		break;
	}
	delete dma_req_item;
}

void RequestFetchUnitNVMe::registerPendingRead(uint64_t address, DMA_Req_Type type, void *object)
{
	DMAReqItem *dma_req_item = new DMAReqItem;
	dma_req_item->Type = type;
	dma_req_item->object = object;
	if (!pending_pcie_reads_.emplace(address, dma_req_item).second) {
		delete dma_req_item;
		throw std::logic_error("RequestFetchUnitNVMe: a PCIe read is already outstanding for host address "
			+ std::to_string(address) + ".");
	}
}

void RequestFetchUnitNVMe::FetchNextRequest(stream_id_type stream_id)
{
	InputStreamNVMe *im = static_cast<InputStreamNVMe *>(host_interface->input_stream_manager->GetInputStream(stream_id));
	const uint64_t address = im->Submission_queue_base_address + im->Submission_head * sizeof(SubmissionQueueEntry);
	registerPendingRead(address, DMA_Req_Type::REQUEST_INFO, (void *)(intptr_t)stream_id);
	host_interface->SendReadMessageToHost(address, sizeof(SubmissionQueueEntry));
}

void RequestFetchUnitNVMe::FetchWriteData(UserRequest *request)
{
	SubmissionQueueEntry *sqe = (SubmissionQueueEntry *)request->ioCommandInfo;
	registerPendingRead(sqe->PRP_entry_1, DMA_Req_Type::WRITE_DATA, (void *)request);
	// PRP_entry_1 is already a complete 64-bit dummy host-memory address.
	// Combining it with PRP_entry_2 corrupts the per-command address and makes
	// concurrent write DMA requests impossible to associate with their buffers.
	host_interface->SendReadMessageToHost(sqe->PRP_entry_1, request->sizeInByte);
}

void RequestFetchUnitNVMe::SendCompletionQueueElement(UserRequest *request, uint16_t sq_head_value)
{
	CompletionQueueEntry *cqe = new CompletionQueueEntry;
	cqe->SQ_Head = sq_head_value;
	// SQ_ID names the submission queue this command was issued to, which is
	// always local to the interface emitting the completion - the stream the
	// request arrived on.  It is never a backend device index: the receiving
	// root complex resolves SQ_ID against its own node vector, and a DPU with
	// one host flow has exactly one node there, so putting a backend device
	// number in this field indexed past the end of that vector.  Backend device
	// identity travels separately, in PCIeMessage::SourceDeviceId.
	cqe->SQ_ID = FLOW_ID_TO_Q_ID(request->streamId);
	cqe->Command_Identifier = ((SubmissionQueueEntry *)request->ioCommandInfo)->Command_Identifier;
	InputStreamNVMe *im = static_cast<InputStreamNVMe *>(host_interface->input_stream_manager->GetInputStream(request->streamId));
	cqe->SF_P = im->Completion_phase;
	host_interface->SendWriteMessageToHost(im->Completion_queue_base_address + im->Completion_tail * sizeof(CompletionQueueEntry), cqe, sizeof(CompletionQueueEntry));
}

void RequestFetchUnitNVMe::SendReadData(UserRequest *request)
{
	SubmissionQueueEntry *sqe = (SubmissionQueueEntry *)request->ioCommandInfo;
	host_interface->SendWriteMessageToHost(sqe->PRP_entry_1, request->data, request->sizeInByte);
}

HostInterfaceNVMe::HostInterfaceNVMe(
	const sim_object_id_type &id,
	LHA_type max_logical_sector_address,
	uint16_t submission_queue_depth,
	uint16_t completion_queue_depth,
	unsigned int no_of_input_streams,
	uint16_t queue_fetch_size,
	unsigned int sectors_per_page,
	DataCacheManagerBase *cache,
	bool fdpEnabled,
	sim_time_type request_processing_delay_ns,
	sim_time_type write_completion_coalescing_delay_ns,
	uint16_t write_completion_coalescing_threshold,
	uint16_t write_completion_coalescing_min_in_flight)
	: HostInterfaceBase(id, HostInterface_Types::NVME, max_logical_sector_address, sectors_per_page, cache, request_processing_delay_ns),
	  submission_queue_depth(submission_queue_depth),
	  completion_queue_depth(completion_queue_depth),
	  no_of_input_streams(no_of_input_streams),
	  nextStreamForRoundRobin_(0),
	  write_completion_coalescing_delay_ns_(write_completion_coalescing_delay_ns),
	  write_completion_coalescing_threshold_(write_completion_coalescing_threshold),
	  write_completion_coalescing_min_in_flight_(write_completion_coalescing_min_in_flight),
	  pending_write_completions_(no_of_input_streams),
	  write_completion_timer_armed_(no_of_input_streams, false),
	  write_completion_timer_generation_(no_of_input_streams, 0)
{
	this->input_stream_manager = new InputStreamManagerNVMe(this, queue_fetch_size, fdpEnabled);
	this->request_fetch_unit = new RequestFetchUnitNVMe(this);
}

stream_id_type HostInterfaceNVMe::CreateNewStream(IOFlowPriorityClass::Priority priority_class,
	LHA_type start_logical_sector_address,
	LHA_type end_logical_sector_address,
	uint64_t submission_queue_base_address,
	uint64_t completion_queue_base_address)
{
	return ((InputStreamManagerNVMe *)input_stream_manager)->CreateNewStream(priority_class, start_logical_sector_address, end_logical_sector_address, submission_queue_base_address, submission_queue_depth, completion_queue_base_address, completion_queue_depth);
}

void HostInterfaceNVMe::ValidateSimulationConfig()
{
	HostInterfaceBase::ValidateSimulationConfig();
	if (this->input_stream_manager == nullptr)
	{
		throw std::logic_error("Input stream manager is not set for Host Interface");
	}
	if (this->request_fetch_unit == nullptr)
	{
		throw std::logic_error("Request fetch unit is not set for Host Interface");
	}
	if ((write_completion_coalescing_delay_ns_ == 0) != (write_completion_coalescing_threshold_ == 0))
	{
		throw std::logic_error("Write completion coalescing delay and threshold must both be zero or both be non-zero");
	}
	if (write_completion_coalescing_threshold_ >= completion_queue_depth)
	{
		throw std::logic_error("Write completion coalescing threshold must be smaller than completion queue depth");
	}
	if (write_completion_coalescing_min_in_flight_ == 0)
	{
		throw std::logic_error("Write completion coalescing minimum in-flight count must be non-zero");
	}
}

void HostInterfaceNVMe::StartSimulation()
{
}

void HostInterfaceNVMe::ExecuteSimulatorEvent(MQSimEngine::SimEvent *event)
{
	if (event->Type == static_cast<int>(HostInterfaceNVMe_EventType::DELAYED_REQUEST_READY)) {
		UserRequest* pl = static_cast<UserRequest*>(event->Parameters);
		((InputStreamManagerNVMe *)input_stream_manager)->HandleNewArrivedRequest(pl);
	} else if (event->Type == static_cast<int>(HostInterfaceNVMe_EventType::WRITE_COMPLETION_COALESCING_TIMEOUT)) {
		WriteCompletionTimerContext *context = static_cast<WriteCompletionTimerContext *>(event->Parameters);
		stream_id_type stream_id = context->Stream_id;
		if (stream_id < write_completion_timer_armed_.size()
			&& write_completion_timer_armed_[stream_id]
			&& context->Generation == write_completion_timer_generation_[stream_id])
		{
			FlushWriteCompletions(stream_id);
		}
		delete context;
	}
}

bool HostInterfaceNVMe::ShouldCoalesceWriteCompletion(
	stream_id_type stream_id,
	unsigned int in_flight_before_completion) const
{
	return write_completion_coalescing_delay_ns_ > 0
		&& write_completion_coalescing_threshold_ > 0
		&& (in_flight_before_completion >= write_completion_coalescing_min_in_flight_
			|| write_completion_timer_armed_[stream_id]);
}

void HostInterfaceNVMe::EnqueueWriteCompletion(stream_id_type stream_id, UserRequest *request)
{
	std::deque<UserRequest *> &pending = pending_write_completions_[stream_id];
	pending.push_back(request);

	if (!write_completion_timer_armed_[stream_id])
	{
		write_completion_timer_armed_[stream_id] = true;
		uint64_t generation = ++write_completion_timer_generation_[stream_id];
		WriteCompletionTimerContext *context = new WriteCompletionTimerContext{stream_id, generation};
		Simulator->RegisterSimEvent(
			Simulator->Time() + write_completion_coalescing_delay_ns_,
			this,
			context,
			static_cast<int>(HostInterfaceNVMe_EventType::WRITE_COMPLETION_COALESCING_TIMEOUT));
	}

	if (pending.size() >= write_completion_coalescing_threshold_)
	{
		FlushWriteCompletions(stream_id);
	}
}

void HostInterfaceNVMe::FlushWriteCompletions(stream_id_type stream_id)
{
	write_completion_timer_armed_[stream_id] = false;
	++write_completion_timer_generation_[stream_id];
	std::deque<UserRequest *> &pending = pending_write_completions_[stream_id];
	InputStreamManagerNVMe *manager = static_cast<InputStreamManagerNVMe *>(input_stream_manager);
	while (!pending.empty())
	{
		UserRequest *request = pending.front();
		pending.pop_front();
		manager->CompleteRequestToHost(request);
	}
}

void HostInterfaceNVMe::HandleFreeSlotAvailableInCache(stream_id_type streamId)
{
	FetchPendingRequests(streamId);
}

void HostInterfaceNVMe::FetchPendingRequests(stream_id_type)
{
	InputStreamManagerNVMe* mgr = static_cast<InputStreamManagerNVMe*>(input_stream_manager);
	if (!mgr->HasPendingStream())
		return;

	stream_id_type stream_id = mgr->GetNextPendingStream();
	InputStreamNVMe* stream = static_cast<InputStreamNVMe*>(input_stream_manager->GetInputStream(stream_id));
	/* Workload Completion Accounting Check.  Submission_head != Submission_tail
	 * used to stand in for "this stream still has an unfetched command", but
	 * both are ring POSITIONS wrapped modulo Submission_queue_size, so a
	 * backlog that is an exact multiple of the configured depth (guaranteed at
	 * depth 1, reachable at any depth under sustained cache backpressure) looks
	 * identical to zero -- see Submission_backlog's declaration
	 * (HostInterfaceNVMe.h). Submission_backlog is the explicit, never-wrapped
	 * count that cannot have that ambiguity. */
	if (stream->Submission_backlog > 0
		&& stream->InProgressRequests < mgr->Queue_fetch_size
		&& CanAcceptMoreUserIO()) {
		mgr->RemoveNextPendingStream();
		request_fetch_unit->FetchNextRequest(stream_id);
		stream->InProgressRequests++;
		stream->Submission_backlog--;
		stream->Submission_head++;
		if (stream->Submission_head == stream->Submission_queue_size) {
			stream->Submission_head = 0;
		}
		return;
	}


	/*
	// 1. Give priority to the triggering stream (stream that just completed or got a free cache slot).
	//    This prevents starvation when a depth-1 stream completes but the pending queue is dominated
	//    by a depth-16 stream.
	InputStreamNVMe* stream = static_cast<InputStreamNVMe*>(input_stream_manager->GetInputStream(streamId));
	if (stream->Submission_head != stream->Submission_tail
		&& stream->InProgressRequests < mgr->Queue_fetch_size
		&& CanAcceptMoreUserIO()) {
		request_fetch_unit->FetchNextRequest(streamId);
		stream->InProgressRequests++;
		stream->Submission_head++;
		if (stream->Submission_head == stream->Submission_queue_size) {
			stream->Submission_head = 0;
		}
		return;
	}


	stream_id_type stream_id = mgr->GetNextPendingStream();
	InputStreamNVMe* stream = static_cast<InputStreamNVMe*>(input_stream_manager->GetInputStream(stream_id));
	if (stream->Submission_head != stream->Submission_tail
		&& stream->InProgressRequests < mgr->Queue_fetch_size
		&& CanAcceptMoreUserIO()) {
		request_fetch_unit->FetchNextRequest(stream_id);
		stream->InProgressRequests++;
		stream->Submission_head++;
		if (stream->Submission_head == stream->Submission_queue_size) {
			stream->Submission_head = 0;
		}
		nextStreamForRoundRobin_ = (stream_id + 1) % no_of_input_streams;
		return;
	}

	// Round-robin over streams to fetch one pending request when triggering stream has none.
	// All checks (CanAcceptMoreUserIO, InProgressRequests) are enforced to avoid overloading
	// transaction_receive_slots and slowing the simulation.
	for (unsigned int i = 0; i < no_of_input_streams; i++) {
		stream_id_type sid = (nextStreamForRoundRobin_ + i) % no_of_input_streams;
		InputStreamNVMe* s = static_cast<InputStreamNVMe*>(input_stream_manager->GetInputStream(sid));
		if (s->Submission_head != s->Submission_tail
			&& s->InProgressRequests < mgr->Queue_fetch_size
			&& CanAcceptMoreUserIO()) {
			request_fetch_unit->FetchNextRequest(sid);
			s->InProgressRequests++;
			s->Submission_head++;
			if (s->Submission_head == s->Submission_queue_size) {
				s->Submission_head = 0;
			}
			nextStreamForRoundRobin_ = (sid + 1) % no_of_input_streams;
			return;
		}
	}*/
}

uint16_t HostInterfaceNVMe::GetSubmissionQueueDepth()
{
	return submission_queue_depth;
}

uint16_t HostInterfaceNVMe::GetCompletionQueueDepth()
{
	return completion_queue_depth;
}

void HostInterfaceNVMe::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
	std::string tmp = name_prefix + ".HostInterface";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "Name";
	std::string val = ID();
	xmlwriter.WriteAttributeString(attr, val);

	// Report the streams this interface HAS, in registration order.
	for (unsigned int stream_id = 0; stream_id < RegisteredStreamCount(); stream_id++)
	{
		std::string tmp = name_prefix + ".IO_Stream";
		xmlwriter.WriteOpenTag(tmp);

		attr = "Stream_ID";
		val = std::to_string(stream_id);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Turnaround_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionTurnaroundTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Execution_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionExecutionTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Transfer_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionTransferTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Waiting_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionWaitingTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Turnaround_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionTurnaroundTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Execution_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionExecutionTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Transfer_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionTransferTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Waiting_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionWaitingTime(stream_id));
		xmlwriter.WriteAttributeString(attr, val);

		/* A5.6 P6-3/P6-4.  Physical host commands at the authoritative device-side
		 * submission/completion boundary (informHostRequestCompleted), split child
		 * or not -- distinct from IOFlowBase's own logical-request counters, which
		 * this cross-checks rather than replaces. Bytes are the device's own
		 * decoded transfer length (sizeInByte), not the host's declared LBA_count. */
		InputStreamBase* phys_stream = input_stream_manager->GetInputStream(stream_id);
		attr = "Physical_Commands_Submitted_Read";
		val = std::to_string(phys_stream->STAT_number_of_read_requests);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Physical_Commands_Submitted_Write";
		val = std::to_string(phys_stream->STAT_number_of_write_requests);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Physical_Commands_Completed_Read";
		val = std::to_string(phys_stream->STAT_number_of_read_requests_completed);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Physical_Commands_Completed_Write";
		val = std::to_string(phys_stream->STAT_number_of_write_requests_completed);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Physical_Bytes_Serviced_Read";
		val = std::to_string(phys_stream->STAT_bytes_serviced_read);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Physical_Bytes_Serviced_Write";
		val = std::to_string(phys_stream->STAT_bytes_serviced_write);
		xmlwriter.WriteAttributeString(attr, val);

		xmlwriter.WriteCloseTag();
	}

	xmlwriter.WriteCloseTag();
}
} // namespace SSD_Components
