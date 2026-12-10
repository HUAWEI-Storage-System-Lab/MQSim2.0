#include "DeviceManager.h"
#include "../sim/Engine.h"
#include "../ssd/Host_Interface_Defs.h"
#include "../ssd/HostInterfaceBase.h"
#include <string>
#include <cstring>

#define NVME_READ_OPCODE 0x0002
#define NVME_WRITE_OPCODE 0x0001
#define NVME_SQ_FULL(Q) (Q.Submission_queue_tail < Q.Submission_queue_size - 1 ? Q.Submission_queue_tail + 1 == Q.Submission_queue_head : Q.Submission_queue_head == 0)

namespace SplitFTLComponents
{
	void DeviceManager::completionThunk(void* ctx, SSD_Components::UserRequest* req)
	{
		static_cast<DeviceManager*>(ctx)->broadcastRequestCompleted(req);
	}

	DeviceManagerBackendQueuePair::DeviceManagerBackendQueuePair(unsigned int ssd_id, uint16_t queue_size,
		Communication_Components::PCIeRootComplex* root_complex,
		uint16_t device_id_for_routing,
		void (*completion_callback)(void*, SSD_Components::UserRequest*),
		void* completion_context,
		DeviceManager* owner,
		sim_time_type cqe_processing_delay_ns)
		: ssd_id_(ssd_id), root_complex_(root_complex),
		device_id_for_routing_(device_id_for_routing), completion_callback_(completion_callback), completion_context_(completion_context),
		owner_(owner), cqe_processing_delay_ns_(cqe_processing_delay_ns)
	{
		// Each backend SSD is an independent NVMe device with a single I/O queue pair at index 1.
		(void)ssd_id;
		nvme_queue_pair_.Submission_queue_head = 0;
		nvme_queue_pair_.Submission_queue_tail = 0;
		nvme_queue_pair_.Submission_queue_size = queue_size;
		nvme_queue_pair_.Completion_queue_head = 0;
		nvme_queue_pair_.Completion_queue_tail = 0;
		nvme_queue_pair_.Completion_queue_size = queue_size;
		nvme_queue_pair_.Submission_queue_memory_base_address = NVMeSubmissionQueueMemoryBase(1);
		nvme_queue_pair_.Submission_tail_register_address_on_device = NVMeSubmissionTailRegister(1);
		nvme_queue_pair_.Completion_queue_memory_base_address = NVMeCompletionQueueMemoryBase(1);
		nvme_queue_pair_.Completion_head_register_address_on_device = NVMeCompletionHeadRegister(1);

		for (uint16_t cmdid = 0; cmdid < queue_size; cmdid++)
			available_command_ids_.insert(cmdid);
		request_queue_in_memory_.resize(queue_size, nullptr);
	}

	void DeviceManagerBackendQueuePair::ConsumePcieMessage(Communication_Components::PCIeMessage* message)
	{
		if (message == nullptr)
			return;
		if (message->Type != Communication_Components::PCIe_Message_Type::WRITE_REQ) {
			return;
		}

		// A backend NVMe read produces two PCIe writes toward DeviceManager:
		// first the data DMA into the DPU buffer, then the CQE.  The old code
		// treated every WRITE_REQ as a CQE, so 4 KiB read data corrupted queue
		// state and eventually made the SSD fetch an already-cleared SQ slot.
		if (message->Address >= DATA_MEMORY_REGION) {
			// Payload contents are intentionally abstract in MQSim.  Link transfer
			// time has already been charged by PCIeLink; completion is carried by
			// the following CQE write.
			return;
		}
		if (message->Payload == nullptr) {
			return;
		}

		/* The entry is VISIBLE here, and from here it is ours: the message that
		 * carried it is not kept, so the entry has to outlive it when consumption
		 * is deferred.  Nothing downstream reads the payload again. */
		CompletionQueueEntry* cqe = (CompletionQueueEntry*)message->Payload;
		message->Payload = nullptr;

		/* Backend_CQE_Processing_Delay is how long the DPU's software takes to
		 * notice this entry.  Each entry waits on its own event, so entries that
		 * become visible together are consumed together rather than queueing
		 * behind one another -- there is no poller and no server here.
		 *
		 * With no delay the original path runs in place, with no event, so the
		 * order of events sharing a timestamp is exactly what it was. */
		if (cqe_processing_delay_ns_ == 0 || owner_ == nullptr) {
			ConsumeCompletionEntry(cqe);
			return;
		}
		Simulator->RegisterSimEvent(Simulator->Time() + cqe_processing_delay_ns_, owner_,
			new PendingBackendCompletion{ this, cqe },
			static_cast<int>(DeviceManagerEventType::BACKEND_CQE_READY));
	}

	/* Everything that follows from the DPU noticing a completion entry, unchanged
	 * from when it ran at visibility: the command identifier returns to the pool,
	 * the submission ring slot is cleared, the completion-queue head advances and
	 * is reported to the backend, the child completion is handed up, and the
	 * backlog is drained into the credits that just came free. */
	void DeviceManagerBackendQueuePair::ConsumeCompletionEntry(CompletionQueueEntry* cqe)
	{
		uint16_t cmd_id = cqe->Command_Identifier;
		nvme_queue_pair_.Submission_queue_head = cqe->SQ_Head;

		SSD_Components::UserRequest* request = nullptr;
		auto it = nvme_software_request_queue_.find(cmd_id);
		if (it != nvme_software_request_queue_.end())
		{
			request = it->second;
			nvme_software_request_queue_.erase(it);
			available_command_ids_.insert(cmd_id);
			// SQ slots may be reused as soon as the device reports SQ_Head,
			// before the older command itself completes.  Do not let an
			// out-of-order completion erase a newer command occupying the same
			// ring slot.
			if (request->backendSqSlot < request_queue_in_memory_.size()
				&& request_queue_in_memory_[request->backendSqSlot] == request)
				request_queue_in_memory_[request->backendSqSlot] = nullptr;
		}

		delete cqe;

		nvme_queue_pair_.Completion_queue_head++;
		if (nvme_queue_pair_.Completion_queue_head == nvme_queue_pair_.Completion_queue_size)
			nvme_queue_pair_.Completion_queue_head = 0;
		root_complex_->WriteToDevice(nvme_queue_pair_.Completion_head_register_address_on_device,
			nvme_queue_pair_.Completion_queue_head, device_id_for_routing_);

		if (request && completion_callback_) {
			if (request->type == SSD_Components::UserRequestType::WRITE)
				pending_write_data_requests_.erase(writeDataAddressFor(request));
			completion_callback_(completion_context_, request);
		}

		TryDrainBacklog();
	}

	void* DeviceManagerBackendQueuePair::ReadMessagePayload(uint64_t address)
	{
		if (address >= DATA_MEMORY_REGION) {
			auto entry = pending_write_data_requests_.find(address);
			if (entry == pending_write_data_requests_.end())
				throw std::invalid_argument(
					"DeviceManagerBackendQueuePair: Write-data DMA has no pending request for address "
					+ std::to_string(address) + ".");
			SSD_Components::UserRequest* owner = entry->second;
			if (owner->data == nullptr)
				owner->data = new char[owner->sizeInByte];
			return owner->data;
		}

		SubmissionQueueEntry* sqe = new SubmissionQueueEntry;
		std::memset(sqe, 0, sizeof(SubmissionQueueEntry));
		uint16_t index = (uint16_t)((address - nvme_queue_pair_.Submission_queue_memory_base_address) / sizeof(SubmissionQueueEntry));
		SSD_Components::UserRequest* request = request_queue_in_memory_[index];

		if (request == nullptr)
		{
			delete sqe;
			throw std::invalid_argument(
				"DeviceManagerBackendQueuePair: missing SQ entry at slot "
				+ std::to_string(index)
				+ " (host head=" + std::to_string(nvme_queue_pair_.Submission_queue_head)
				+ ", host tail=" + std::to_string(nvme_queue_pair_.Submission_queue_tail)
				+ ", address=" + std::to_string(address) + ")");
		}

		sqe->Command_Identifier = request->backendCmdId;
		sqe->Command_specific[3] = request->backendTargetSsdId;
		if (request->type == SSD_Components::UserRequestType::READ)
		{
			sqe->Opcode = NVME_READ_OPCODE;
			sqe->Command_specific[0] = (uint32_t)request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->sizeInSectors)) & (uint32_t)(0x0000ffff);
			sqe->PRP_entry_1 = DATA_MEMORY_REGION;
			sqe->PRP_entry_2 = DATA_MEMORY_REGION + 0x1000;
		}
		else if (request->type == SSD_Components::UserRequestType::TRIM)
		{
			/* A deallocate names a range and moves no data, so it carries the same
			 * dword layout as a read and no data phase at all: no PRP write-data
			 * address, and nothing registered in pending_write_data_requests_.
			 * It used to fall into the write branch below and be submitted to the
			 * backend as an NVMe WRITE -- which would have written the range the
			 * host asked to have invalidated.  Unreachable before this stage,
			 * because no DPU topology forwarded a TRIM. */
			sqe->Opcode = NVME_DSM_OPCODE;
			sqe->Command_specific[0] = (uint32_t)request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->sizeInSectors)) & (uint32_t)(0x0000ffff);
			sqe->PRP_entry_1 = DATA_MEMORY_REGION;
			sqe->PRP_entry_2 = DATA_MEMORY_REGION + 0x1000;
		}
		else
		{
			sqe->Opcode = NVME_WRITE_OPCODE;
			sqe->Command_specific[0] = (uint32_t)request->Start_LBA;
			sqe->Command_specific[1] = (uint32_t)(request->Start_LBA >> 32);
			sqe->Command_specific[2] = ((uint32_t)((uint16_t)request->sizeInSectors)) & (uint32_t)(0x0000ffff);
			// PRP_entry_1 carries the per-command write-data address, in the same
			// encoding the host side already uses; only entry 1 is read back, so
			// entry 2 stays the dummy it has always been.
			const uint64_t write_data_address = writeDataAddressFor(request);
			sqe->PRP_entry_1 = write_data_address;
			sqe->PRP_entry_2 = DATA_MEMORY_REGION + 0x1000;
			if (!pending_write_data_requests_.emplace(write_data_address, request).second) {
				delete sqe;
				throw std::logic_error(
					"DeviceManagerBackendQueuePair: duplicate write-data address "
					+ std::to_string(write_data_address)
					+ " for backend command " + std::to_string(request->backendCmdId) + ".");
			}
		}
		return sqe;
	}

	bool DeviceManagerBackendQueuePair::SubmitRequest(SSD_Components::UserRequest* request)
	{
		if (NVME_SQ_FULL(nvme_queue_pair_) || available_command_ids_.empty())
			return false;

		uint16_t cmd_id = *available_command_ids_.begin();
		available_command_ids_.erase(available_command_ids_.begin());
		request->backendCmdId = cmd_id;
		request->backendSqSlot = nvme_queue_pair_.Submission_queue_tail;
		request->backendTargetSsdId = (uint32_t)ssd_id_;
		nvme_software_request_queue_[cmd_id] = request;
		request_queue_in_memory_[nvme_queue_pair_.Submission_queue_tail] = request;

		nvme_queue_pair_.Submission_queue_tail++;
		if (nvme_queue_pair_.Submission_queue_tail == nvme_queue_pair_.Submission_queue_size)
			nvme_queue_pair_.Submission_queue_tail = 0;

		root_complex_->WriteToDevice(nvme_queue_pair_.Submission_tail_register_address_on_device,
			nvme_queue_pair_.Submission_queue_tail, device_id_for_routing_);
		return true;
	}

	void DeviceManagerBackendQueuePair::EnqueueRequest(SSD_Components::UserRequest* request)
	{
		pending_backlog_.push_back(request);
	}

	void DeviceManagerBackendQueuePair::TryDrainBacklog()
	{
		while (!pending_backlog_.empty() && !NVME_SQ_FULL(nvme_queue_pair_) && !available_command_ids_.empty()) {
			SSD_Components::UserRequest* request = pending_backlog_.front();
			if (!SubmitRequest(request))
				break;
			pending_backlog_.pop_front();
		}
	}

	DeviceManager::DeviceManager(const sim_object_id_type& id,
		unsigned int ssd_device_count,
		std::vector<SSD_Components::HostInterfaceBase*>& ssd_interfaces,
		std::vector<Communication_Components::PCIeLink*>& pcie_links,
		BackendPCIeTopology topology,
		/* Confirmed genuinely unused here, not a missing step --
		 * StorageSubsystemBuilder.cpp already passes these same two
		 * values directly into each PCIeLink's own constructor BEFORE
		 * building the pcie_links vector this constructor also receives,
		 * so bandwidth/lane-count timing is already modeled on the link
		 * objects themselves by the time this runs. */
		double /*backend_pcie_bandwidth*/,
		int /*backend_pcie_lane_count*/,
		uint16_t backend_queue_depth,
		sim_time_type backend_cqe_processing_delay_ns)
		: MQSimEngine::SimObject(id),
		ssd_interfaces_(ssd_interfaces),
		pcie_links_(pcie_links)
	{
		const uint16_t queue_size = ResolveBackendQueueDepth(backend_queue_depth);

		if (topology == BackendPCIeTopology::STAR)
		{
			Communication_Components::PCIeLink* link = pcie_links_[0];
			std::vector<Communication_Components::PCIeNode*> host_nodes;
			for (unsigned int i = 0; i < ssd_device_count; i++)
			{
				auto* qp = new DeviceManagerBackendQueuePair(i, queue_size, nullptr, (uint16_t)i, DeviceManager::completionThunk, this,
					this, backend_cqe_processing_delay_ns);
				backend_queue_pairs_.push_back(qp);
				host_nodes.push_back(qp);
			}
			auto* root_complex = new Communication_Components::PCIeRootComplex(link, HostInterface_Types::NVME, host_nodes, true);
			backend_root_complexes_.push_back(root_complex);
			link->SetRootComplex(root_complex);
			for (auto* qp : backend_queue_pairs_)
				qp->SetRootComplex(root_complex);
		}
		else
		{
			for (unsigned int i = 0; i < ssd_device_count; i++)
			{
				Communication_Components::PCIeLink* link = pcie_links_[i];
				std::vector<Communication_Components::PCIeNode*> host_nodes;
				auto* qp = new DeviceManagerBackendQueuePair(i, queue_size, nullptr, 0, DeviceManager::completionThunk, this,
					this, backend_cqe_processing_delay_ns);
				backend_queue_pairs_.push_back(qp);
				host_nodes.push_back(qp);
				auto* root_complex = new Communication_Components::PCIeRootComplex(link, HostInterface_Types::NVME, host_nodes);
				backend_root_complexes_.push_back(root_complex);
				link->SetRootComplex(root_complex);
				qp->SetRootComplex(root_complex);
			}
		}
	}

	DeviceManager::~DeviceManager()
	{
		// backend_queue_pairs_ and backend_root_complexes_ are the only two
		// things this class allocates itself (see the constructor above); both
		// vectors hold exclusively-owned heap objects, each with a trivial
		// (implicit) destructor, none of which dereferences the other during
		// its own teardown. ssd_interfaces_ and pcie_links_ are borrowed and
		// are not touched here.
		for (auto* qp : backend_queue_pairs_) {
			delete qp;
		}
		backend_queue_pairs_.clear();

		for (auto* root_complex : backend_root_complexes_) {
			delete root_complex;
		}
		backend_root_complexes_.clear();
	}

	void DeviceManager::StartSimulation() {}
	void DeviceManager::ValidateSimulationConfig() {}
	void DeviceManager::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		if (event->Type != static_cast<int>(DeviceManagerEventType::BACKEND_CQE_READY)) {
			return;
		}
		auto* pending = static_cast<PendingBackendCompletion*>(event->Parameters);
		pending->Queue_pair->ConsumeCompletionEntry(pending->Cqe);
		delete pending;
	}

	void DeviceManager::HandleUserRequest(SSD_Components::UserRequest* request, unsigned int target_ssd_id)
	{
		if (target_ssd_id >= backend_queue_pairs_.size() || ssd_interfaces_[target_ssd_id] == nullptr)
		{
			PRINT_ERROR("Invalid SSD ID " + std::to_string(target_ssd_id))
			return;
		}
		request->IsLongLivedRequest = true;
		request->backendTargetSsdId = (uint32_t)target_ssd_id;
		DeviceManagerBackendQueuePair* qp = backend_queue_pairs_[target_ssd_id];
		if (!qp->SubmitRequest(request))
			qp->EnqueueRequest(request);
	}

	void DeviceManager::ConnectToRequestCompletedSignal(RequestCompletedHandlerType function, void* context)
	{
		connected_request_completed_handlers_.push_back(std::make_pair(context, function));
	}

	void DeviceManager::broadcastRequestCompleted(SSD_Components::UserRequest* request)
	{
		if (request_completed_target_ != nullptr)
			request_completed_target_->OnRequestCompleted(request);
		for (auto& binding : connected_request_completed_handlers_)
			binding.second(binding.first, request);
	}
}
