#ifndef SATAHBA_H
#define SATAHBA_H

#include <stdint.h>
#include <unordered_map>
#include <set>
#include <list>
#include "../sim/Sim_Defs.h"
#include "../sim/SimObject.h"
#include "HostIORequest.h"
#include "IOFlows/IOFlowBase.h"
#include "../communication/PCIeRootComplex.h"
#include "../communication/PCIeNode.h"

namespace Host_Components
{
/* A5.4 P4 shared queue-capacity fix.  The old form inferred fullness from
 * tail+1==head, the classic circular-buffer convention that sacrifices one
 * slot to tell full from empty -- so a ring allocated with exactly
 * Submission_queue_size entries could only ever hold size-1 of them, and a
 * configured depth of 1 reported itself permanently full with nothing ever
 * admitted. `Q.queue` (NCQControlStructure::queue, directly below) already
 * holds exactly one entry per command currently admitted to the device and
 * not yet completed -- inserted the instant a command is admitted
 * (SATAHBA::ExecuteSimulatorEvent's SUBMIT_IO_REQUEST case and its own
 * waiting-drain loop) and erased the instant it completes
 * (CONSUME_IO_REQUEST) -- so its size is the true physical occupancy,
 * independent of where head/tail happen to sit. Comparing it directly
 * against the configured capacity uses every slot the ring was actually
 * allocated with, including the one the old arithmetic could never reach,
 * and resolves the head==tail ambiguity (full vs. empty) explicitly instead
 * of by construction, so depth 1 now admits exactly one command at a time.
 * Submission_queue_head/tail and SATA_UPDATE_SQ_TAIL below are unchanged:
 * they still address request_queue_in_memory and drive the doorbell/SQ-tail
 * writes to the device, a concern this fix does not touch. */
#define SATA_SQ_FULL(Q) (Q.queue.size() >= Q.Submission_queue_size)
#define SATA_UPDATE_SQ_TAIL(Q)  Q.Submission_queue_tail++;\
						if (Q.Submission_queue_tail == Q.Submission_queue_size)\
							Q.Submission_queue_tail = 0;

	struct NCQControlStructure //SATA native command queue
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
		/* Keyed by the command identifier the request was submitted under -- an
		 * identity, never a time.  See host_command_identifier_type (N-07). */
		std::unordered_map<host_command_identifier_type, HostIORequest*> queue;//Contains the I/O requests that are enqueued in the NCQ
	};

	enum class HBA_Sim_Events {SUBMIT_IO_REQUEST, CONSUME_IO_REQUEST};

	class IOFlowBase;
	class SATAHBA : public MQSimEngine::SimObject, public Communication_Components::PCIeNode
	{
	public:
		SATAHBA(sim_object_id_type id, uint16_t ncq_size, sim_time_type hba_processing_delay, Communication_Components::PCIeRootComplex* pcie_root_complex, std::vector<Host_Components::IOFlowBase*>* IO_flows);
		~SATAHBA();
		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		void SubmitIoRequest(HostIORequest* request);
		void SATAConsumeIoRequest(CompletionQueueEntry* cqe);
		SubmissionQueueEntry* ReadNcqEntry(uint64_t address);
		const NCQControlStructure* GetSataNcqInfo();
		void SetIoFlows(std::vector<Host_Components::IOFlowBase*>* IO_flows);
		void SetRootComplex(Communication_Components::PCIeRootComplex*);
		void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override;
		void* ReadMessagePayload(uint64_t address) override;
	private:
		/* Confirmed write-only -- every bare `ncq_size` inside the
		 * constructor's own body refers to the constructor PARAMETER of
		 * the same name (which shadows this member there), not this field;
		 * no other method reads it. */
		sim_time_type hba_processing_delay;//This estimates the processing delay of the whole SATA software and hardware layers to send/receive a SATA message
		Communication_Components::PCIeRootComplex * pcie_root_complex;
		std::vector<Host_Components::IOFlowBase*>* IO_flows;
		NCQControlStructure sata_ncq;
		std::set<uint16_t> available_command_ids;
		std::vector<HostIORequest*> request_queue_in_memory;
		std::list<HostIORequest*> waiting_requests_for_submission;//The I/O requests that are still waiting (since the I/O queue is full) to be enqueued in the I/O queue 
		void updateAndSubmitNcqCompletionInfo();
		std::queue<CompletionQueueEntry*> consume_requests;
		std::queue<HostIORequest*> host_requests;
	};
}

#endif // !SATAHBA_H
