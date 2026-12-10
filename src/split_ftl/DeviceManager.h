#ifndef DEVICEMANAGER_H
#define DEVICEMANAGER_H

#include "../sim/SimObject.h"
#include "../ssd/UserRequest.h"
#include "../ssd/HostInterfaceBase.h"
#include "../communication/PCIeSwitch.h"
#include "../communication/PCIeLink.h"
#include "../communication/PCIeRootComplex.h"
#include "../communication/CommunicationDefinitions.h"
#include "../ssd/Host_Interface_Defs.h"
#include "DPUParameterSet.h"
#include "HostFTLBase.h"
#include <vector>
#include <set>
#include <unordered_map>
#include <deque>

namespace SplitFTLComponents
{
	/* kDefaultBackendQueueDepth and ResolveBackendQueueDepth now live in
	 * DPUParameterSet.h, beside the Backend_Queue_Depth field they resolve. */
	inline constexpr uint16_t kSplitFtlHostQueueDepth = 64;

	class DeviceManager;
	class DeviceManagerBackendQueuePair;

	/* DeviceManager had no events of its own; this is the only one, and the type
	 * is checked explicitly so an unrelated event can never be mistaken for it. */
	enum class DeviceManagerEventType : int { BACKEND_CQE_READY = 1 };

	/* A backend completion entry the DPU can see but has not consumed yet.  It
	 * carries its own queue pair because the event is delivered to the device
	 * manager, which owns them all, and it owns the entry until consumption. */
	struct PendingBackendCompletion
	{
		DeviceManagerBackendQueuePair* Queue_pair;
		CompletionQueueEntry* Cqe;
	};

	/* Marked final because ~DeviceManager() now deletes these
	 * through their own (most-derived) DeviceManagerBackendQueuePair* type --
	 * see backend_queue_pairs_ below. PCIeNode (the base) has pure virtual
	 * methods and no virtual destructor, which is otherwise exactly the
	 * shape -Wdelete-non-abstract-non-virtual-dtor warns about; `final` is
	 * the standard, minimal statement that no further derivation can turn
	 * this delete into base-pointer slicing, and it reflects how this class
	 * is actually used -- nothing derives from it. */
	class DeviceManagerBackendQueuePair final : public Communication_Components::PCIeNode
	{
	public:
		DeviceManagerBackendQueuePair(unsigned int ssd_id, uint16_t queue_size,
			Communication_Components::PCIeRootComplex* root_complex,
			uint16_t device_id_for_routing,
			void (*completion_callback)(void*, SSD_Components::UserRequest*),
			void* completion_context,
			DeviceManager* owner = nullptr,
			sim_time_type cqe_processing_delay_ns = 0);

		void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override;
		/* The consumption half, split out so it can be run later.  Public because
		 * the device manager's event runs it; it is not called from anywhere else. */
		void ConsumeCompletionEntry(CompletionQueueEntry* cqe);
		void* ReadMessagePayload(uint64_t address) override;

		bool SubmitRequest(SSD_Components::UserRequest* request);
		void EnqueueRequest(SSD_Components::UserRequest* request);
		void TryDrainBacklog();
		void SetRootComplex(Communication_Components::PCIeRootComplex* rc) { root_complex_ = rc; }

	private:
		unsigned int ssd_id_;
		/* queue_size_ confirmed write-only -- every bare use inside
		 * this constructor's own body refers to the constructor parameter
		 * of the same name (which shadows this member there); no other
		 * method reads it. */
		Communication_Components::PCIeRootComplex* root_complex_;
		uint16_t device_id_for_routing_;
		void (*completion_callback_)(void*, SSD_Components::UserRequest*);
		void* completion_context_;
		/* The simulation object the deferred-consumption event is delivered to.
		 * This queue pair is a PCIeNode, not a SimObject, so it cannot receive one
		 * itself. */
		DeviceManager* owner_;
		sim_time_type cqe_processing_delay_ns_;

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
		} nvme_queue_pair_;

		std::set<uint16_t> available_command_ids_;
		std::vector<SSD_Components::UserRequest*> request_queue_in_memory_;
		std::unordered_map<uint16_t, SSD_Components::UserRequest*> nvme_software_request_queue_;
		std::deque<SSD_Components::UserRequest*> pending_backlog_;
		// A queue pair may have several writes awaiting their data DMA at once, so
		// the outstanding set is keyed on the per-command write-data address carried
		// by the submission queue entry.  An incoming DMA then identifies its own
		// owner from the address alone, independently of arrival order.
		std::unordered_map<uint64_t, SSD_Components::UserRequest*> pending_write_data_requests_;
		uint64_t writeDataAddressFor(const SSD_Components::UserRequest* request) const
		{
			return NVMeWriteDataAddress((uint16_t)ssd_id_, request->backendCmdId);
		}
	};

	class DeviceManager : public MQSimEngine::SimObject
	{
	public:
		DeviceManager(const sim_object_id_type& id,
			unsigned int ssd_device_count,
			std::vector<SSD_Components::HostInterfaceBase*>& ssd_interfaces,
			std::vector<Communication_Components::PCIeLink*>& pcie_links,
			BackendPCIeTopology topology,
			double backend_pcie_bandwidth,
			int backend_pcie_lane_count,
			uint16_t backend_queue_depth = kDefaultBackendQueueDepth,
			sim_time_type backend_cqe_processing_delay_ns = 0);
		/* Releases backend_queue_pairs_ and backend_root_complexes_,
		 * the two arrays this constructor allocates internally with `new` and
		 * that nothing previously freed. ssd_interfaces_ and pcie_links_ are
		 * borrowed from StorageSubsystemBuilder (now owned and released by
		 * DPUDevice) and are correctly left untouched here. */
		~DeviceManager() override;

		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

		void HandleUserRequest(SSD_Components::UserRequest* request, unsigned int target_ssd_id);

		typedef void(*RequestCompletedHandlerType)(void* context, SSD_Components::UserRequest*);
		void ConnectToRequestCompletedSignal(RequestCompletedHandlerType function, void* context);
		void SetRequestCompletedTarget(SplitFTLComponents::HostFTLBase* target) { request_completed_target_ = target; }

	private:
		static void completionThunk(void* ctx, SSD_Components::UserRequest* req);
		void broadcastRequestCompleted(SSD_Components::UserRequest* request);

		/* ssd_device_count_/topology_ confirmed write-only -- every
		 * bare use inside this constructor's own body refers to the
		 * constructor parameters of the same names (which shadow these
		 * members there); no other method reads either. */
		std::vector<SSD_Components::HostInterfaceBase*> ssd_interfaces_;
		std::vector<Communication_Components::PCIeLink*> pcie_links_;
		std::vector<DeviceManagerBackendQueuePair*> backend_queue_pairs_;
		std::vector<Communication_Components::PCIeRootComplex*> backend_root_complexes_;
		std::vector<std::pair<void*, RequestCompletedHandlerType> > connected_request_completed_handlers_;
		SplitFTLComponents::HostFTLBase* request_completed_target_ = nullptr;
	};
}

#endif // !DEVICEMANAGER_H
