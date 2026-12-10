#ifndef HOSTINTERFACEBASE_H
#define HOSTINTERFACEBASE_H

#include <vector>
#include "../sim/SimObject.h"
#include "../sim/SimReporter.h"
#include "../communication/PCIeSwitch.h"
#include "../communication/PCIeMessage.h"
#include "../communication/PCIeNode.h"
#include "UserRequest.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include <stdint.h>
#include <cstring>

namespace SplitFTLComponents {
	class DPUHostInterface;
}

namespace SSD_Components
{
#define COPYDATA(DEST,SRC,SIZE) if(Simulator->IsIntegratedExecutionMode()) {DEST = new char[SIZE]; memcpy(DEST, SRC, SIZE);} else DEST = SRC;
#define DELETE_REQUEST_NVME(REQ) \
	delete (SubmissionQueueEntry*)REQ->ioCommandInfo; \
	if (REQ->data != nullptr) { delete[] (char*)REQ->data; REQ->data = nullptr; } \
	for (auto& __tr : REQ->transactionList) { delete __tr; } \
	REQ->transactionList.clear(); \
	delete REQ;

	class DataCacheManagerBase;
	class HostInterfaceBase;

	class InputStreamBase
	{
	public:
		InputStreamBase();
		virtual ~InputStreamBase();
		unsigned int STAT_number_of_read_requests;
		unsigned int STAT_number_of_write_requests;
		unsigned int STAT_number_of_read_transactions;
		unsigned int STAT_number_of_write_transactions;
		sim_time_type STAT_sum_of_read_transactions_execution_time, STAT_sum_of_read_transactions_transfer_time, STAT_sum_of_read_transactions_waiting_time;
		sim_time_type STAT_sum_of_write_transactions_execution_time, STAT_sum_of_write_transactions_transfer_time, STAT_sum_of_write_transactions_waiting_time;

		/* A5.6 P6-3/P6-4 (A4STAT-03).  STAT_number_of_read/write_requests above
		 * already count PHYSICAL host commands at the one authoritative boundary
		 * every command -- split child or not -- passes through exactly once:
		 * HandleNewArrivedRequest, reached straight from the device's own decode
		 * of the raw SQE (NVMe) / register write (SATA). This is their completion
		 * mirror, incremented in informHostRequestCompleted (NVMe and SATA both),
		 * the equally singular point every completed physical command passes
		 * through before its completion entry is sent to the host -- so a split
		 * logical request's two children are two completions here, and an
		 * unsplit request is one, uniformly, with no flow-specific code needed.
		 *
		 * STAT_bytes_serviced_read/write accumulate request->sizeInByte at that
		 * same point -- the DEVICE's own decode of the command's transfer length
		 * (HostInterfaceNVMe.cpp / HostInterfaceSATA.cpp: `sqe->Command_specific[2]
		 * & 0xffff`), independent of the host-side HostIORequest::LBA_count
		 * IOFlowBase's own Bytes_Transferred is computed from. Nothing before this
		 * stage cross-checked the two; a test now can, and for every
		 * currently-supported configuration they reconcile exactly, since this
		 * device never models a command whose executed size differs from its
		 * decoded one. There is no device-level failure signal at this layer (see
		 * IOFlowBase's own completion path for where a failed physical command is
		 * handled), so every counted completion here is, today, unconditionally a
		 * successful one -- failed-bytes exclusion is therefore satisfied
		 * vacuously rather than by a branch that has nothing to exclude yet. */
		uint64_t STAT_number_of_read_requests_completed;
		uint64_t STAT_number_of_write_requests_completed;
		uint64_t STAT_bytes_serviced_read;
		uint64_t STAT_bytes_serviced_write;
	};

	class InputStreamManagerBase
	{
		friend class RequestFetchUnitBase;
		friend class RequestFetchUnitNVMe;
		friend class RequestFetchUnitSATA;
		friend class SplitFTLComponents::DPUHostInterface;
	public:
		InputStreamManagerBase(HostInterfaceBase* host_interface);
		virtual ~InputStreamManagerBase();
		virtual void HandleNewArrivedRequest(UserRequest* request) = 0;
		virtual void HandleArrivedWriteData(UserRequest* request) = 0;
		virtual void HandleServicedRequest(UserRequest* request) = 0;
		void UpdateTransactionStatistics(NVMTransaction* transaction);
		uint32_t GetAverageReadTransactionTurnaroundTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageReadTransactionExecutionTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageReadTransactionTransferTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageReadTransactionWaitingTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageWriteTransactionTurnaroundTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageWriteTransactionExecutionTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageWriteTransactionTransferTime(stream_id_type stream_id);//in microseconds
		uint32_t GetAverageWriteTransactionWaitingTime(stream_id_type stream_id);//in microseconds
		InputStreamBase* GetInputStream(stream_id_type stream_id) const { return input_streams[stream_id]; }
		size_t GetInputStreamCount() const { return input_streams.size(); }
	protected:
		HostInterfaceBase* host_interface;
		virtual void segmentUserRequest(UserRequest* user_request) = 0;
		std::vector<InputStreamBase*> input_streams;
	};

	class RequestFetchUnitBase
	{
	public:
		RequestFetchUnitBase(HostInterfaceBase* host_interface);
		virtual ~RequestFetchUnitBase();
		virtual void FetchNextRequest(stream_id_type stream_id) = 0;
		virtual void FetchWriteData(UserRequest* request) = 0;
		virtual void SendReadData(UserRequest* request) = 0;
		virtual void ProcessPcieWriteMessage(uint64_t, void *, unsigned int) = 0;
		virtual void ProcessPcieReadMessage(uint64_t, void *, unsigned int) = 0;
	protected:
		enum class DMA_Req_Type { REQUEST_INFO, WRITE_DATA };
		struct DMAReqItem
		{
			DMA_Req_Type Type;
			void * object;
		};
		HostInterfaceBase* host_interface;
		std::list<DMAReqItem*> dma_list;
	};

	class HostInterfaceBase : public MQSimEngine::SimObject, public MQSimEngine::SimReporter, public Communication_Components::PCIeNode
	{
		friend class InputStreamManagerBase;
		friend class InputStreamManagerNVMe;
		friend class InputStreamManagerSATA;
		friend class RequestFetchUnitBase;
		friend class RequestFetchUnitNVMe;
		friend class RequestFetchUnitSATA;
		friend class SplitFTLComponents::DPUHostInterface;
	public:
		HostInterfaceBase(const sim_object_id_type& id,
			HostInterface_Types type,
			LHA_type max_logical_sector_address, 
			unsigned int sectors_per_page,
			DataCacheManagerBase* cache,
			sim_time_type request_processing_delay_ns = 0);
		virtual ~HostInterfaceBase();
		sim_time_type GetRequestProcessingDelayNs() const { return request_processing_delay_ns_; }
		virtual sim_time_type GetRequestProcessingDelayNs(UserRequestType request_type) const
		{
			(void)request_type;
			return request_processing_delay_ns_;
		}
		void SetupTriggers() override;
		void ValidateSimulationConfig() override;

		// Handlers carry the instance they belong to; there is no context-free
		// overload, because a handler that has to find its owner some other way
		// ends up finding a static one shared by every device.
		typedef void(*UserRequestArrivedHandlerWithContextType)(void*, UserRequest*);
		void ConnectToUserRequestArrivedSignal(UserRequestArrivedHandlerWithContextType function, void* context)
		{
			connected_user_request_arrived_with_context_.push_back({ context, function });
		}

		void ConsumePcieMessage(Communication_Components::PCIeMessage* message) override
		{
			if (message->Type == Communication_Components::PCIe_Message_Type::READ_COMP) {
				request_fetch_unit->ProcessPcieReadMessage(message->Address, message->Payload, message->PayloadSize);
			} else {
				request_fetch_unit->ProcessPcieWriteMessage(message->Address, message->Payload, message->PayloadSize);
			}
			delete message;
		}
		void* ReadMessagePayload(uint64_t) override { return nullptr; }  // Device-side; not used when receiving messages
	
		virtual void SendReadMessageToHost(uint64_t addresss, unsigned int request_read_data_size);
		virtual void SendWriteMessageToHost(uint64_t addresss, void* message, unsigned int message_size);

		HostInterface_Types GetType() { return type; }
		InputStreamManagerBase* GetInputStreamManager() { return input_stream_manager; }
		void AttachDeviceToPCIe(Communication_Components::PCIeSwitch* pcie_switch, uint16_t pcieDeviceId = 0);
		virtual bool CanAcceptMoreUserIO() const;
		LHA_type GetMaxLogicalSectorAddress();
		unsigned int GetNoOfLHAsInAnNVMWriteUnit();
		unsigned int GetSectorsPerPage() const { return sectors_per_page; }
		virtual void ScheduleDeferredFetchRetry(stream_id_type) {}
		virtual bool ShouldDeleteUserRequestAfterCompletion(UserRequest*) { return true; }
		virtual bool ShouldCoalesceWriteCompletion(stream_id_type, unsigned int) const { return false; }
		virtual void EnqueueWriteCompletion(stream_id_type, UserRequest*) {}
		virtual void NotifyUserRequestServiced(UserRequest* request) { if (input_stream_manager) input_stream_manager->HandleServicedRequest(request); }
		virtual void NotifyFreeSlotAvailableInCache(stream_id_type streamId) { HandleFreeSlotAvailableInCache(streamId); }
		bool HasDeviceLevelCacheManager() const { return cache != nullptr; }
		void SetSplitFtlBackend(bool enabled) { splitFtlBackend_ = enabled; }
		bool IsSplitFtlBackend() const { return splitFtlBackend_; }
		void SetSplitFtlStarCompletionRouting(bool enabled) { splitFtlStarCompletionRouting_ = enabled; }
		bool UseSplitFtlStarCompletionRouting() const { return splitFtlStarCompletionRouting_; }
	protected:
		virtual void FetchPendingRequests(stream_id_type) {}
		HostInterface_Types type;
		LHA_type max_logical_sector_address;
		unsigned int sectors_per_page;
		// Owned here and deleted by ~HostInterfaceBase.  Null until the derived
		// interface's constructor body creates them - which NVMe, SATA and the DPU
		// interface all do - and null for good in a subclass that creates neither.
		//
		// They had no initialiser at all, so before that assignment both held
		// whatever the storage happened to contain: `GetInputStreamManager()`
		// returned that, the `if (input_stream_manager)` guard in
		// NotifyUserRequestServiced treated it as a live object, and the
		// destructor deleted it.
		InputStreamManagerBase* input_stream_manager = nullptr;
		RequestFetchUnitBase* request_fetch_unit = nullptr;
		DataCacheManagerBase* cache;
		std::vector<std::pair<void*, UserRequestArrivedHandlerWithContextType>> connected_user_request_arrived_with_context_;

		void broadcastUserRequestArrivalSignal(UserRequest* user_request)
		{
			for (auto& pair : connected_user_request_arrived_with_context_) {
				pair.second(pair.first, user_request);
			}
		}

	protected:
		sim_time_type request_processing_delay_ns_;
		virtual void HandleFreeSlotAvailableInCache(stream_id_type) {}
	private:
		Communication_Components::PCIeSwitch* pcieSwitch_;
		uint16_t pcieDeviceId_ = 0;
		bool splitFtlBackend_ = false;
		bool splitFtlStarCompletionRouting_ = false;
	};
}

#endif // !HOSTINTERFACEBASE_H
