#include "SATAHBA.h"
#include "../communication/CommunicationDefinitions.h"
#include "../sim/Engine.h"

namespace Host_Components
{
	SATAHBA::SATAHBA(sim_object_id_type id,
		uint16_t ncq_size,
		sim_time_type hba_processing_delay,
		Communication_Components::PCIeRootComplex* pcie_root_complex,
		std::vector<Host_Components::IOFlowBase*>* IO_flows) :
			MQSimEngine::SimObject(id),
			hba_processing_delay(hba_processing_delay),
			pcie_root_complex(pcie_root_complex),
			IO_flows(IO_flows)
	{
		for (uint16_t cmdid = 0; cmdid < (uint16_t)(0xffffffff); cmdid++) {
			available_command_ids.insert(cmdid);
		}
		HostIORequest* t = nullptr;
		for (uint16_t cmdid = 0; cmdid < ncq_size; cmdid++) {
			request_queue_in_memory.push_back(t);
		}
		sata_ncq.Submission_queue_size = ncq_size;
		sata_ncq.Submission_queue_head = 0;
		sata_ncq.Submission_queue_tail = 0;
		sata_ncq.Completion_queue_size = ncq_size;
		sata_ncq.Completion_queue_head = 0;
		sata_ncq.Completion_queue_tail = 0;
		sata_ncq.Submission_queue_memory_base_address = NVMeSubmissionQueueMemoryBase(1);
		sata_ncq.Submission_tail_register_address_on_device = NCQ_SUBMISSION_REGISTER;
		sata_ncq.Completion_queue_memory_base_address = NVMeCompletionQueueMemoryBase(1);
		sata_ncq.Completion_head_register_address_on_device = NCQ_COMPLETION_REGISTER;
	}

	SATAHBA::~SATAHBA()
	{
		for (auto &req : sata_ncq.queue) {
			if (req.second) {
				delete req.second;
			}
		}
		for (auto &req : waiting_requests_for_submission) {
			if (req) {
				delete req;
			}
		}
	}

	void SATAHBA::StartSimulation()
	{
	}

	void SATAHBA::ValidateSimulationConfig()
	{
	}

	void SATAHBA::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		switch ((HBA_Sim_Events)event->Type)
		{
			case HBA_Sim_Events::CONSUME_IO_REQUEST:
			{
				CompletionQueueEntry* cqe = consume_requests.front();
				consume_requests.pop();
				/* N-26: the same defect N-4 fixed on the NVMe path, on the SATA one.
				 * `sata_ncq.queue` is a map, so operator[] on a command identifier that
				 * names no outstanding request silently INSERTED a null entry, and the
				 * dereference below then read through it -- twice, since the flow is
				 * selected by a field of the request. */
				auto outstanding = sata_ncq.queue.find(cqe->Command_Identifier);
				if (outstanding == sata_ncq.queue.end() || outstanding->second == nullptr) {
					PRINT_ERROR("SATA completion for command identifier " << cqe->Command_Identifier
						<< " names no outstanding request. " << sata_ncq.queue.size()
						<< " request(s) outstanding on the native command queue. A completion that "
						<< "names no live request means the device completed a command the host "
						<< "never submitted, completed one twice, or corrupted the identifier.")
				}
				HostIORequest* request = outstanding->second;
				sata_ncq.queue.erase(outstanding);
				available_command_ids.insert(cqe->Command_Identifier);
				sata_ncq.Submission_queue_head = cqe->SQ_Head;

				/* The flow is chosen by an identifier carried in the request, so it is
				 * bounded here rather than trusted: an out-of-range index would read past
				 * the end of the flow vector and call through whatever it found. */
				if (IO_flows == nullptr || request->Source_flow_id >= IO_flows->size()) {
					PRINT_ERROR("SATA completion for command identifier " << cqe->Command_Identifier
						<< " names source flow " << request->Source_flow_id << ", but there "
						<< (IO_flows == nullptr ? 0 : IO_flows->size()) << " I/O flow(s).")
				}
				/* ConsumeSataCompletion, not deliverSataCompletion or
				 * sataConsumeIoRequest directly. Two things happen in order once this
				 * is called: (1) ConsumeSataCompletion applies Host_Completion_Check_Delay
				 * -- this HBA has made the completion visible to the device/transport
				 * side of the link (NCQ head advanced, command id recycled, all just
				 * above), but host software has not yet detected and acted on it; (2)
				 * once that elapses, deliverSataCompletion reuses Phase 3's
				 * parent-child aggregation for an oversized SATA request's children
				 * -- submitIoRequest splits for SATA exactly as it does for NVMe, so a
				 * child completing here must be recognized as one before the
				 * generator's own override ever sees it. An unsplit request's sole
				 * command is unaffected by either step beyond the delay: with none
				 * configured, ConsumeSataCompletion calls deliverSataCompletion in
				 * place, which calls sataConsumeIoRequest immediately when it finds no
				 * parent for it -- byte-for-byte what this call site called before
				 * either of them existed. */
				((*IO_flows)[request->Source_flow_id])->ConsumeSataCompletion(request);

				updateAndSubmitNcqCompletionInfo();

				//If the submission queue is not full anymore, then enqueue waiting requests
				while (waiting_requests_for_submission.size() > 0) {
					if (!SATA_SQ_FULL(sata_ncq) && available_command_ids.size() > 0)
					{
						HostIORequest* new_req = waiting_requests_for_submission.front();
						waiting_requests_for_submission.pop_front();
						if (sata_ncq.queue[*available_command_ids.begin()] != nullptr) {
							PRINT_ERROR("Unexpteced situation in SATAHBA! Overwriting a waiting I/O request in the queue!")
						} else {
							new_req->IO_queue_info = *available_command_ids.begin();
							sata_ncq.queue[*available_command_ids.begin()] = new_req;
							available_command_ids.erase(available_command_ids.begin());
							request_queue_in_memory[sata_ncq.Submission_queue_tail] = new_req;
							SATA_UPDATE_SQ_TAIL(sata_ncq);
						}
						new_req->Enqueue_time = Simulator->Time();
						pcie_root_complex->WriteToDevice(sata_ncq.Submission_tail_register_address_on_device, sata_ncq.Submission_queue_tail);//Based on NVMe protocol definition, the updated tail pointer should be informed to the device
					} else {
						break;
					}
				}

				delete cqe;

				if(consume_requests.size() > 0) {
					Simulator->RegisterSimEvent(Simulator->Time() + hba_processing_delay, this, nullptr, static_cast<int>(HBA_Sim_Events::CONSUME_IO_REQUEST));
				}
				break;
			}
			case HBA_Sim_Events::SUBMIT_IO_REQUEST:
			{
				HostIORequest* request = host_requests.front();
				host_requests.pop();

				//If the hardware queue is full
				if (SATA_SQ_FULL(sata_ncq) || available_command_ids.size() == 0) {
					waiting_requests_for_submission.push_back(request);
				} else {
					if (sata_ncq.queue[*available_command_ids.begin()] != nullptr) {
						PRINT_ERROR("Unexpteced situation in IOFlowBase! Overwriting an unhandled I/O request in the queue!")
					} else {
						request->IO_queue_info = *available_command_ids.begin();
						sata_ncq.queue[*available_command_ids.begin()] = request;
						available_command_ids.erase(available_command_ids.begin());
						request_queue_in_memory[sata_ncq.Submission_queue_tail] = request;
						SATA_UPDATE_SQ_TAIL(sata_ncq);
					}
					request->Enqueue_time = Simulator->Time();
					pcie_root_complex->WriteToDevice(sata_ncq.Submission_tail_register_address_on_device, sata_ncq.Submission_queue_tail);//Based on NVMe protocol definition, the updated tail pointer should be informed to the device
				}

				if (host_requests.size() > 0) {
					Simulator->RegisterSimEvent(Simulator->Time() + hba_processing_delay, this, nullptr, static_cast<int>(HBA_Sim_Events::SUBMIT_IO_REQUEST));
				}

				break;
			}
		} //switch ((HBA_Sim_Events)event->Type)
	}

	void SATAHBA::SubmitIoRequest(HostIORequest* request)
	{
		host_requests.push(request);
		if (host_requests.size() == 1) {
			Simulator->RegisterSimEvent(Simulator->Time() + hba_processing_delay, this, nullptr, static_cast<int>(HBA_Sim_Events::SUBMIT_IO_REQUEST));
		}
	}

	void SATAHBA::SATAConsumeIoRequest(CompletionQueueEntry* cqe)
	{
		consume_requests.push(cqe);
		if (consume_requests.size() == 1) {
			Simulator->RegisterSimEvent(Simulator->Time() + hba_processing_delay, this, nullptr, static_cast<int>(HBA_Sim_Events::CONSUME_IO_REQUEST));
		}
	}

	SubmissionQueueEntry* SATAHBA::ReadNcqEntry(uint64_t address)
	{
		SubmissionQueueEntry* ncq_entry = new SubmissionQueueEntry;
		const uint64_t idx64 = (address - sata_ncq.Submission_queue_memory_base_address) / sizeof(SubmissionQueueEntry);
		HostIORequest* request = request_queue_in_memory[(uint16_t)idx64];
		
		if (request == nullptr) {
			throw std::invalid_argument("SATA HBA: Request to access an NCQ entry that does not exist.");
		}

		ncq_entry->Command_Identifier = request->IO_queue_info;
		//For simplicity, MQSim's SATA host interface uses NVMe opcodes
		if (request->Type == Host_IO_Request_Type::READ) {
			ncq_entry->Opcode = NVME_READ_OPCODE;
			ncq_entry->Command_specific[0] = (uint32_t)request->Start_LBA;
			ncq_entry->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			ncq_entry->Command_specific[2] = ((uint32_t)((uint16_t)request->LBA_count)) & (uint32_t)(0x0000ffff);
			ncq_entry->PRP_entry_1 = (DATA_MEMORY_REGION);//Dummy addresses, just to emulate data read/write access
			ncq_entry->PRP_entry_2 = (DATA_MEMORY_REGION + 0x1000);//Dummy addresses
		} else {
			ncq_entry->Opcode = NVME_WRITE_OPCODE;
			ncq_entry->Command_specific[0] = (uint32_t)request->Start_LBA;
			ncq_entry->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			ncq_entry->Command_specific[2] = ((uint32_t)((uint16_t)request->LBA_count)) & (uint32_t)(0x0000ffff);
			/* A5.4 P4 fix: NVMeReadSqe also carries the FDP placement identifier through
			 * Command_specific[4]/[5] (the same "hack to communicate FDP data" its own
			 * comment names); this call site never did, so an FDP-enabled SATA write
			 * always arrived at the block manager with no placement identifier. */
			ncq_entry->Command_specific[4] = request->Placement_Identifier.Reclaim_Group_Identifier;
			ncq_entry->Command_specific[5] = request->Placement_Identifier.placementHandle;
			/* A5.4 P4 fix: every SATA write was previously encoded with the SAME fixed
			 * dummy address (DATA_MEMORY_REGION), because this call site -- unlike
			 * IOFlowBase::NVMeReadSqe, which it otherwise mirrors -- never allocated a
			 * per-command write-data buffer. SATAHBA has no such buffer of its own (SATA
			 * has one shared NCQ, not a per-flow queue), so it calls back into the flow
			 * that owns this request to register one, exactly as NVMeReadSqe does inline. */
			const uint64_t write_data_address = (*IO_flows)[request->Source_flow_id]->RegisterSataWriteDataBuffer(request);
			ncq_entry->PRP_entry_1 = write_data_address;//Dummy address uniquely identifies this write DMA
			ncq_entry->PRP_entry_2 = write_data_address + 0x1000;//Dummy second PRP
		}

		return ncq_entry;
	}

	void SATAHBA::updateAndSubmitNcqCompletionInfo()
	{
		sata_ncq.Completion_queue_head++;
		if (sata_ncq.Completion_queue_head == sata_ncq.Completion_queue_size) {
			sata_ncq.Completion_queue_head = 0;
		}
		pcie_root_complex->WriteToDevice(sata_ncq.Completion_head_register_address_on_device, sata_ncq.Completion_queue_head);//Based on NVMe protocol definition, the updated head pointer should be informed to the device
	}

	const NCQControlStructure* SATAHBA::GetSataNcqInfo()
	{
		return &sata_ncq;
	}

	void SATAHBA::SetIoFlows(std::vector<Host_Components::IOFlowBase*>* IO_flows)
	{
		this->IO_flows = IO_flows;
	}

	void SATAHBA::SetRootComplex(Communication_Components::PCIeRootComplex* pcie_root_complex)
	{
		this->pcie_root_complex = pcie_root_complex;
	}

	void SATAHBA::ConsumePcieMessage(Communication_Components::PCIeMessage* message)
	{
		/* A5.4 P4 fix: `message` is NOT this call's to free. It arrives here via
		 * PCIeRootComplex::ConsumePcieMessage (PCIeRootComplex.h), whose own body
		 * deletes `message` unconditionally once this call returns -- the same
		 * contract IOFlowBase::ConsumePcieMessage already honors on the NVMe path
		 * (see its comment: "PCIeMessage has no destructor, so deleting the
		 * message that carried it does not free it"). Deleting it here as well
		 * double-freed it: every SATA write that completed past the first NCQ
		 * slot's worth of in-flight commands corrupted the heap on this message,
		 * surfacing as a segfault several events later rather than here. */
		CompletionQueueEntry* cqe = (CompletionQueueEntry*)message->Payload;
		consume_requests.push(cqe);
		if (consume_requests.size() == 1) {
			Simulator->RegisterSimEvent(Simulator->Time() + hba_processing_delay, this, nullptr, static_cast<int>(HBA_Sim_Events::CONSUME_IO_REQUEST));
		}
	}

	void* SATAHBA::ReadMessagePayload(uint64_t address)
	{
		/* A5.4 P4 fix: a device-initiated write-data fetch (FetchWriteData) reads from a
		 * DATA_MEMORY_REGION-based address, not an NCQ submission-queue slot. SATAHBA
		 * previously routed EVERY read through ReadNcqEntry regardless, so the first such
		 * fetch divided an address around 0xFF0000000000 by sizeof(SubmissionQueueEntry)
		 * and indexed request_queue_in_memory with the (truncated) result -- this is what
		 * "SATA HBA: Request to access an NCQ entry that does not exist" actually was.
		 * IOFlowBase::ReadMessagePayload already makes exactly this distinction for the
		 * NVMe path; SATAHBA defers to it here instead of duplicating it, because the
		 * buffer that answers a write-data read is owned by the flow that issued the
		 * write (RegisterSataWriteDataBuffer, called from ReadNcqEntry above), not by
		 * the shared HBA. */
		if (address >= DATA_MEMORY_REGION) {
			uint16_t flow_id = 0;
			if (!TryDecodeNVMeWriteDataAddress(address, flow_id) || IO_flows == nullptr
				|| flow_id >= IO_flows->size()) {
				throw std::invalid_argument("SATA HBA: write-data read names no owning I/O flow.");
			}
			return (*IO_flows)[flow_id]->ReadMessagePayload(address);
		}
		return ReadNcqEntry(address);
	}
}
