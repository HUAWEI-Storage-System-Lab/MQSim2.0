#include <cstdint>
#include "../sim/Engine.h"
#include "HostInterfaceSATA.h"
#include "../communication/CommunicationDefinitions.h"
#include "DataCacheManagerBase.h"

namespace SSD_Components
{
	InputStreamSATA::~InputStreamSATA()
	{
		for (auto &user_request : Waiting_user_requests) {
			delete user_request;
		}
		for (auto &user_request : Completed_user_requests) {
			delete user_request;
		}
	}

	InputStreamManagerSATA::InputStreamManagerSATA(HostInterfaceBase* host_interface, uint16_t ncq_depth,
		LHA_type start_logical_sector_address, LHA_type end_logical_sector_address, bool fdpEnabled, uint16_t queue_fetch_size) :
		InputStreamManagerBase(host_interface), ncq_depth(ncq_depth), fdpEnabled_(fdpEnabled), queue_fetch_size_(queue_fetch_size)
	{
		if (end_logical_sector_address < start_logical_sector_address) {
			PRINT_ERROR("Error in allocating address range to a stream in host interface: the start address should be smaller than the end address.")
		}
		InputStreamSATA* input_stream = new InputStreamSATA(start_logical_sector_address, end_logical_sector_address, 0, 0);
		this->input_streams.push_back(input_stream);
	}

	void InputStreamManagerSATA::SetNcqAddress(uint64_t submission_queue_base_address, uint64_t completion_queue_base_address)
	{
		((InputStreamSATA*)this->input_streams[SATA_STREAM_ID])->Submission_queue_base_address = submission_queue_base_address;
		((InputStreamSATA*)this->input_streams[SATA_STREAM_ID])->Completion_queue_base_address = completion_queue_base_address;
	}

	inline void InputStreamManagerSATA::SubmissionQueueTailPointerUpdate(uint16_t tail_pointer_value)
	{
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_tail = tail_pointer_value;
		/* Workload Completion Accounting Check: this call is the device-side
		 * receipt of exactly one newly-admitted host-side command -- see
		 * Submission_backlog's declaration (HostInterfaceSATA.h). Incremented
		 * here unconditionally, before the fetch-or-defer decision below, so a
		 * cache-backpressure deferral still leaves the backlog accurately
		 * reflecting one unfetched command. */
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_backlog++;
		/* A5.4 P4 NCQ-capacity fix: gated by InProgressRequests < queue_fetch_size_,
		 * matching InputStreamManagerNVMe::SubmissionQueueTailPointerUpdate exactly.
		 * Previously this had NO fetch-concurrency gate at all -- CanAcceptMoreUserIO()
		 * is cache backpressure, a different concern -- so the device could fetch
		 * (and so report, via Submission_head_informed_to_host in every completion's
		 * CQE.SQ_Head) far more commands than it had actually finished, letting the
		 * HBA's adopted Submission_queue_head race ahead of real completions and
		 * SATA_SQ_FULL under-count genuinely outstanding commands. If the gate fails
		 * here, HostInterfaceSATA::FetchPendingRequests (now gated the same way)
		 * resumes the fetch once an in-flight one completes and HandleServicedRequest
		 * calls it -- SATA has exactly one stream, so no multi-stream pending queue
		 * is needed the way NVMe's AddPendingStream provides one. */
		if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->InProgressRequests < queue_fetch_size_
			&& host_interface->CanAcceptMoreUserIO()) {
			((HostInterfaceSATA*)host_interface)->request_fetch_unit->FetchNextRequest(SATA_STREAM_ID);
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->InProgressRequests++;
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_backlog--;
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head++;
			if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head == ncq_depth) {
				((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head = 0;
			}
		}
	}

	inline void InputStreamManagerSATA::CompletionQueueHeadPointerUpdate(uint16_t head_pointer_value)
	{
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_head = head_pointer_value;
		/* A5.4 P4 shared queue-capacity fix: the host has just acknowledged consuming
		 * exactly one completion-queue entry -- see Completion_queue_occupancy's
		 * declaration (HostInterfaceSATA.h) for why this replaces head/tail
		 * arithmetic for the full/empty distinction. The backlog drain just below,
		 * when it fires, re-increments this from informHostRequestCompleted. */
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_queue_occupancy--;

		if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completed_user_requests.size() > 0) {
			UserRequest* request = ((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completed_user_requests.front();
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completed_user_requests.pop_front();
			informHostRequestCompleted(request);
			if (!request->IsLongLivedRequest) {
				DELETE_REQUEST_NVME(request);
			}
		}
	}

	inline void InputStreamManagerSATA::HandleNewArrivedRequest(UserRequest* request)
	{
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head_informed_to_host++;
		if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head_informed_to_host == ncq_depth) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head_informed_to_host = 0;
		}
		if (request->type == UserRequestType::READ) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Waiting_user_requests.push_back(request);
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_number_of_read_requests++;
			segmentUserRequest(request);

			((HostInterfaceSATA*)host_interface)->broadcastUserRequestArrivalSignal(request);
		} else {//This is a write request
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Waiting_user_requests.push_back(request);
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_number_of_write_requests++;
			((HostInterfaceSATA*)host_interface)->request_fetch_unit->FetchWriteData(request);
		}
	}

	inline void InputStreamManagerSATA::HandleArrivedWriteData(UserRequest* request)
	{
		segmentUserRequest(request);
		((HostInterfaceSATA*)host_interface)->broadcastUserRequestArrivalSignal(request);
	}

	inline void InputStreamManagerSATA::HandleServicedRequest(UserRequest* request)
	{
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Waiting_user_requests.remove(request);
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->InProgressRequests--;

		DEBUG("** Host Interface: Request #" << request->ID << " is finished")

		//If this is a read request, then the read data should be written to host memory
		if (request->type == UserRequestType::READ) {
			((HostInterfaceSATA*)host_interface)->request_fetch_unit->SendReadData(request);
		}

		// Try to fetch pending requests (used from both HandleServicedRequest and HandleFreeSlotAvailableInCache).
		((HostInterfaceSATA*)host_interface)->FetchPendingRequests(request->streamId);

		/* A5.4 P4 shared queue-capacity fix.  This used to infer "completion queue
		 * full" from Completion_tail/Completion_head arithmetic -- the same
		 * sacrifice-one-slot circular-buffer convention as SATA_SQ_FULL, degenerate
		 * the same way at ncq_depth 1 (see Completion_queue_occupancy's declaration
		 * in HostInterfaceSATA.h): Completion_head and Completion_tail are both
		 * always 0 there, so the old check reported full from the very first
		 * completion and the device never informed the host of a single one.
		 * Measured end to end: a depth-1 run reported "Simulation complete" at exit
		 * 0 with 0 of 20 generated requests serviced. Completion_queue_occupancy is
		 * the true count of entries posted and not yet acknowledged, independent of
		 * where head/tail sit. */
		if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_queue_occupancy >= ncq_depth) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completed_user_requests.push_back(request);//Wait while the completion queue is full
			return;
		}

		informHostRequestCompleted(request);//Completion queue is not full, so the device can DMA the completion queue entry to the host
		if (!request->IsLongLivedRequest) {
			DELETE_REQUEST_NVME(request);
		}
	}

	inline void InputStreamManagerSATA::informHostRequestCompleted(UserRequest* request)
	{
		/* A5.6 P6-3/P6-4.  Mirrors HostInterfaceNVMe's informHostRequestCompleted:
		 * the one point every completed PHYSICAL command passes through exactly
		 * once, split child or not, so SATA and NVMe share one definition. */
		if (request->type == UserRequestType::READ) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_number_of_read_requests_completed++;
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_bytes_serviced_read += request->sizeInByte;
		} else if (request->type == UserRequestType::WRITE) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_number_of_write_requests_completed++;
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->STAT_bytes_serviced_write += request->sizeInByte;
		}
		((RequestFetchUnitSATA*)((HostInterfaceSATA*)host_interface)->request_fetch_unit)->SendCompletionQueueElement(request, ((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Submission_head_informed_to_host);
		/* A5.4 P4 shared queue-capacity fix: one more entry the device has actually
		 * posted and the host has not yet acknowledged -- see
		 * Completion_queue_occupancy's declaration (HostInterfaceSATA.h). */
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_queue_occupancy++;
		((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_tail++;//Next free slot in the completion queue
		
		//Circular queue implementation
		if (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_tail == ncq_depth) {
			((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Completion_tail = 0;
		}
	}

	void InputStreamManagerSATA::segmentUserRequest(UserRequest* user_request)
	{
		LHA_type lsa = user_request->Start_LBA;
		unsigned int req_size = user_request->sizeInSectors;

		page_status_type access_status_bitmap = 0;
		unsigned int handled_sectors_count = 0;
		unsigned int transaction_size = 0;
		while (handled_sectors_count < req_size) {
			//Check if LSA is in the correct range allocted to the stream
			if (lsa < ((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Start_logical_sector_address || lsa >((InputStreamSATA*)input_streams[SATA_STREAM_ID])->End_logical_sector_address) {
				lsa = ((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Start_logical_sector_address
				+ (lsa % (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->End_logical_sector_address - (((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Start_logical_sector_address)));
			}
			LHA_type internal_lsa = lsa - ((InputStreamSATA*)input_streams[SATA_STREAM_ID])->Start_logical_sector_address;//For each flow, all lsa's should be translated into a range starting from zero

			transaction_size = host_interface->sectors_per_page - (unsigned int)(lsa % host_interface->sectors_per_page);
			if (handled_sectors_count + transaction_size >= req_size) {
				transaction_size = req_size - handled_sectors_count;
			}
			LPA_type lpa = internal_lsa / host_interface->sectors_per_page;

			page_status_type temp = ~(0xffffffffffffffff << (int)transaction_size);
			access_status_bitmap = temp << (int)(internal_lsa % host_interface->sectors_per_page);

			if (user_request->type == UserRequestType::READ) {
				NVMTransactionFlashRD* transaction = new NVMTransactionFlashRD(Transaction_Source_Type::USERIO, SATA_STREAM_ID,
					transaction_size * SECTOR_SIZE_IN_BYTE, lpa, NO_PPA, user_request, 0, access_status_bitmap, CurrentTimeStamp);
				user_request->transactionList.push_back(transaction);
				input_streams[SATA_STREAM_ID]->STAT_number_of_read_transactions++;
			} else {//user_request->Type == UserRequestType::WRITE
				/* A5.4 P4 fix: mirrors InputStreamManagerNVMe::segmentUserRequest. The
				 * overload used unconditionally below hard-codes
				 * fdpPlacementIdentifier(*FDPPlacementIdentifierType::Null()) -- it never
				 * reads user_request->fdpPlacementIdentifier at all -- so every SATA write
				 * reached FlashBlockManagerFDP with no placement identifier even once the
				 * identifier was correctly decoded onto user_request above. */
				NVMTransactionFlashWR* transaction;
				if (fdpEnabled_) {
					transaction = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, SATA_STREAM_ID,
						transaction_size * SECTOR_SIZE_IN_BYTE, lpa, user_request, user_request->priorityClass,
						user_request->fdpPlacementIdentifier, 0, nullptr, access_status_bitmap, CurrentTimeStamp);
				} else {
					transaction = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, SATA_STREAM_ID,
						transaction_size * SECTOR_SIZE_IN_BYTE, lpa, user_request, 0, access_status_bitmap, CurrentTimeStamp);
				}
				user_request->transactionList.push_back(transaction);
				input_streams[SATA_STREAM_ID]->STAT_number_of_write_transactions++;
			}

			lsa = lsa + transaction_size;
			handled_sectors_count += transaction_size;
		}
	}

	RequestFetchUnitSATA::RequestFetchUnitSATA(HostInterfaceBase* host_interface, uint16_t ncq_depth) :
		RequestFetchUnitBase(host_interface), current_phase(0xffff), number_of_sent_cqe(0), ncq_depth(ncq_depth) {}

	void RequestFetchUnitSATA::ProcessPcieWriteMessage(uint64_t address, void * payload, unsigned int)
	{
		HostInterfaceSATA* hi = (HostInterfaceSATA*)host_interface;
		uint64_t val = (uint64_t)payload;
		switch (address)
		{
			case NCQ_SUBMISSION_REGISTER:
				((InputStreamManagerSATA*)(hi->input_stream_manager))->SubmissionQueueTailPointerUpdate((uint16_t)val);
				break;
			case NCQ_COMPLETION_REGISTER:
				((InputStreamManagerSATA*)(hi->input_stream_manager))->CompletionQueueHeadPointerUpdate((uint16_t)val);
				break;
			default:
				throw std::invalid_argument("Unknown register is written in RequestFetchUnitSATA!");
		}
	}

	void RequestFetchUnitSATA::ProcessPcieReadMessage(uint64_t, void * payload, unsigned int payload_size)
	{
		HostInterfaceSATA* hi = (HostInterfaceSATA*)host_interface;
		DMAReqItem* dma_req_item = dma_list.front();
		dma_list.pop_front();


		switch (dma_req_item->Type)
		{
			case DMA_Req_Type::REQUEST_INFO:
			{
				UserRequest* new_request = new UserRequest;
				new_request->ioCommandInfo = payload;
				new_request->streamId = (stream_id_type)((uint64_t)(dma_req_item->object));
				new_request->statInitiationTime = Simulator->Time();
				SubmissionQueueEntry* sqe = (SubmissionQueueEntry*)payload;
				sim_time_type processingDelayNS = host_interface->GetRequestProcessingDelayNs();
				switch (sqe->Opcode)
				{
					case SATA_READ_OPCODE:
						new_request->type = UserRequestType::READ;
						new_request->Start_LBA = ((LHA_type)sqe->Command_specific[1]) << 32 | (LHA_type)sqe->Command_specific[0];//Command Dword 10 and Command Dword 11
						new_request->sizeInSectors = sqe->Command_specific[2] & (LHA_type)(0x0000ffff);
						new_request->sizeInByte = new_request->sizeInSectors * SECTOR_SIZE_IN_BYTE;
						break;
					case SATA_WRITE_OPCODE:
						new_request->type = UserRequestType::WRITE;
						new_request->Start_LBA = ((LHA_type)sqe->Command_specific[1]) << 32 | (LHA_type)sqe->Command_specific[0];//Command Dword 10 and Command Dword 11
						new_request->sizeInSectors = sqe->Command_specific[2] & (LHA_type)(0x0000ffff);
						new_request->sizeInByte = new_request->sizeInSectors * SECTOR_SIZE_IN_BYTE;
						/* A5.4 P4 fix: the NVMe path decodes the same two fields (see
						 * HostInterfaceNVMe::ProcessPcieReadMessage) into fdpPlacementIdentifier.
						 * This one never did, so every SATA write arrived at segmentUserRequest
						 * carrying UserRequest's default (unset) placement identifier regardless
						 * of what SATAHBA::ReadNcqEntry encoded. */
						new_request->fdpPlacementIdentifier.reclaimGroupIdentifier = sqe->Command_specific[4];
						new_request->fdpPlacementIdentifier.placementHandle = sqe->Command_specific[5];
						break;
					default:
						throw std::invalid_argument("SATA command is not supported!");
				}
				if (processingDelayNS > 0) {
					Simulator->RegisterSimEvent(Simulator->Time() + processingDelayNS, host_interface, new_request, static_cast<int>(HostInterfaceSATA_EventType::DELAYED_REQUEST_READY));
				}
				else {
					((InputStreamManagerSATA*)(hi->input_stream_manager))->HandleNewArrivedRequest(new_request);
				}
				break;
			}
			case DMA_Req_Type::WRITE_DATA:
			{
				/* A5.4 P4 fix: COPYDATA's non-integrated branch is a plain pointer
				 * alias (`DEST = SRC`), not a copy -- see its definition in
				 * HostInterfaceBase.h. `payload` here is, since the P4 write-data
				 * fix above, the HOST-owned std::vector<char>'s own storage
				 * (IOFlowBase::pending_write_data_buffers_). Aliasing onto it made
				 * this UserRequest's `data` point INTO that vector; this object's
				 * later cleanup (DELETE_REQUEST_NVME) then did `delete[] data`,
				 * freeing memory the vector still owned, so the HOST's own erase of
				 * that buffer on completion double-freed it. RequestFetchUnitNVMe's
				 * identical WRITE_DATA case never aliases -- it always allocates its
				 * own `new char[copySize]` and memcpy's into it -- so it matches
				 * that instead of COPYDATA. */
				UserRequest* write_request = (UserRequest*)dma_req_item->object;
				if (write_request->data == nullptr) {
					write_request->data = new char[payload_size];
				}
				if (payload != nullptr) {
					memcpy(write_request->data, payload, payload_size);
				}
				((InputStreamManagerSATA*)(hi->input_stream_manager))->HandleArrivedWriteData(write_request);
				break;
			}
			default:
				break;
		}

		delete dma_req_item;
	}

	void RequestFetchUnitSATA::FetchNextRequest(stream_id_type)
	{
		DMAReqItem* dma_req_item = new DMAReqItem;
		dma_req_item->Type = DMA_Req_Type::REQUEST_INFO;
		dma_req_item->object = (void *)SATA_STREAM_ID;
		dma_list.push_back(dma_req_item);

		HostInterfaceSATA* hi = (HostInterfaceSATA*)host_interface;
		InputStreamSATA* im = ((InputStreamSATA*)hi->input_stream_manager->input_streams[SATA_STREAM_ID]);
		host_interface->SendReadMessageToHost(im->Submission_queue_base_address + im->Submission_head * sizeof(SubmissionQueueEntry), sizeof(SubmissionQueueEntry));
	}

	void RequestFetchUnitSATA::FetchWriteData(UserRequest* request)
	{
		DMAReqItem* dma_req_item = new DMAReqItem;
		dma_req_item->Type = DMA_Req_Type::WRITE_DATA;
		dma_req_item->object = (void *)request;
		dma_list.push_back(dma_req_item);

		SubmissionQueueEntry* sqe = (SubmissionQueueEntry*)request->ioCommandInfo;
		// PRP_entry_1 is already a complete 64-bit dummy host-memory address.
		// Combining it with PRP_entry_2 corrupts the per-command address and makes
		// the fetch target the wrong (or no) write-data buffer. See the identical
		// fix in RequestFetchUnitNVMe::FetchWriteData.
		host_interface->SendReadMessageToHost(sqe->PRP_entry_1, request->sizeInByte);
	}

	void RequestFetchUnitSATA::SendCompletionQueueElement(UserRequest* request, uint16_t sq_head_value)
	{
		HostInterfaceSATA* hi = (HostInterfaceSATA*)host_interface;
		CompletionQueueEntry* cqe = new CompletionQueueEntry;
		cqe->SQ_Head = sq_head_value;
		cqe->SQ_ID = FLOW_ID_TO_Q_ID(SATA_STREAM_ID);
		cqe->SF_P = 0x0001 & current_phase;
		cqe->Command_Identifier = ((SubmissionQueueEntry*)request->ioCommandInfo)->Command_Identifier;
		InputStreamSATA* im = ((InputStreamSATA*)hi->input_stream_manager->input_streams[SATA_STREAM_ID]);
		host_interface->SendWriteMessageToHost(im->Completion_queue_base_address + im->Completion_tail * sizeof(CompletionQueueEntry), cqe, sizeof(CompletionQueueEntry));
		number_of_sent_cqe++;
		if (number_of_sent_cqe % ncq_depth == 0) {
			if (current_phase == 0xffff) {//According to protocol specification, the value of the Phase Tag is inverted each pass through the Completion Queue
				current_phase = 0xfffe;
			} else {
				current_phase = 0xffff;
			}
		}
	}

	void RequestFetchUnitSATA::SendReadData(UserRequest* request)
	{
		SubmissionQueueEntry* sqe = (SubmissionQueueEntry*)request->ioCommandInfo;
		host_interface->SendWriteMessageToHost(sqe->PRP_entry_1, request->data, request->sizeInByte);
	}

	HostInterfaceSATA::HostInterfaceSATA(const sim_object_id_type& id,
		const uint16_t ncq_depth, const LHA_type max_logical_sector_address, const unsigned int sectors_per_page, DataCacheManagerBase* cache,
		sim_time_type request_processing_delay_ns, bool fdpEnabled, uint16_t queue_fetch_size) :
		HostInterfaceBase(id, HostInterface_Types::SATA, max_logical_sector_address, sectors_per_page, cache, request_processing_delay_ns),
		ncq_depth(ncq_depth), queue_fetch_size_(queue_fetch_size)
	{
		this->input_stream_manager = new InputStreamManagerSATA(this, ncq_depth, 0, max_logical_sector_address, fdpEnabled, queue_fetch_size);
		this->request_fetch_unit = new RequestFetchUnitSATA(this, ncq_depth);
	}

	void HostInterfaceSATA::SetNcqAddress(const uint64_t submission_queue_base_address, const uint64_t completion_queue_base_address)
	{
		((InputStreamManagerSATA*)this->input_stream_manager)->SetNcqAddress(submission_queue_base_address, completion_queue_base_address);
	}

	void HostInterfaceSATA::ValidateSimulationConfig()
	{
		HostInterfaceBase::ValidateSimulationConfig();
		if (this->input_stream_manager == nullptr) {
			throw std::logic_error("Input stream manager is not set for Host Interface");
		}
		if (this->request_fetch_unit == nullptr) {
			throw std::logic_error("Request fetch unit is not set for Host Interface");
		}
	}

	void HostInterfaceSATA::StartSimulation() {}

	void HostInterfaceSATA::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) 
	{
		if (event->Type == static_cast<int>(HostInterfaceSATA_EventType::DELAYED_REQUEST_READY)) {
			UserRequest* pl = static_cast<UserRequest*>(event->Parameters);
			/* A5.4 P4 fix: HandleNewArrivedRequest hands `pl` to code that keeps it alive
			 * well past this call -- Waiting_user_requests, and for a WRITE the dma_list
			 * entry FetchWriteData queues for the write-data fetch that has not happened
			 * yet. Deleting it here freed a request that was still in flight; a later
			 * COPYDATA/HandleArrivedWriteData into it then wrote through freed memory
			 * (and HandleServicedRequest / DELETE_REQUEST_NVME would delete it a second
			 * time on completion). The NVMe path's identical DELAYED_REQUEST_READY handler
			 * (HostInterfaceNVMe::ExecuteSimulatorEvent) never deletes here, for the same
			 * reason. */
			((InputStreamManagerSATA*)input_stream_manager)->HandleNewArrivedRequest(pl);
		}
	}

	void HostInterfaceSATA::HandleFreeSlotAvailableInCache(stream_id_type streamId)
	{
		FetchPendingRequests(streamId);
	}

	void HostInterfaceSATA::FetchPendingRequests(stream_id_type)
	{
		InputStreamSATA* stream = static_cast<InputStreamSATA*>(input_stream_manager->GetInputStream(SATA_STREAM_ID));
		/* A5.4 P4 NCQ-capacity fix: gated by queue_fetch_size_, not ncq_depth -- see
		 * InputStreamManagerSATA::queue_fetch_size_'s comment for why conflating the
		 * two let far more commands be genuinely outstanding at once than the
		 * configured native-queue depth permits.
		 *
		 * Workload Completion Accounting Check: Submission_head != Submission_tail
		 * used to stand in for "there is a doorbell-announced command still
		 * unfetched", but both are ring positions wrapped modulo ncq_depth, so a
		 * backlog that is an exact multiple of the configured depth (guaranteed
		 * at depth 1) looked identical to zero -- see Submission_backlog's
		 * declaration (HostInterfaceSATA.h). */
		if (stream->Submission_backlog > 0 && stream->InProgressRequests < queue_fetch_size_) {
			request_fetch_unit->FetchNextRequest(SATA_STREAM_ID);
			stream->InProgressRequests++;
			stream->Submission_backlog--;
			stream->Submission_head++;
			if (stream->Submission_head == ncq_depth) {
				stream->Submission_head = 0;
			}
		}
	}

	void HostInterfaceSATA::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
	{
		std::string tmp = name_prefix + ".HostInterface";
		xmlwriter.WriteOpenTag(tmp);

		std::string attr = "Name";
		std::string val = ID();
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Turnaround_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionTurnaroundTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Execution_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionExecutionTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Transfer_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionTransferTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Read_Transaction_Waiting_Time";
		val = std::to_string(input_stream_manager->GetAverageReadTransactionWaitingTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Turnaround_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionTurnaroundTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Execution_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionExecutionTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Transfer_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionTransferTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		attr = "Average_Write_Transaction_Waiting_Time";
		val = std::to_string(input_stream_manager->GetAverageWriteTransactionWaitingTime(SATA_STREAM_ID));
		xmlwriter.WriteAttributeString(attr, val);

		/* A5.6 P6-3/P6-4.  Mirrors HostInterfaceNVMe::ReportResultsInXML -- see its
		 * comment for what these fields are and are not. */
		InputStreamBase* phys_stream = input_stream_manager->GetInputStream(SATA_STREAM_ID);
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

	uint16_t HostInterfaceSATA::GetNcqDepth()
	{
		return ncq_depth;
	}
}