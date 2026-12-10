#ifndef DPUHOSTINTERFACE_H
#define DPUHOSTINTERFACE_H

#include <vector>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <queue>
#include "../sim/SimEvent.h"
#include "../ssd/HostInterfaceBase.h"
#include "../ssd/HostInterfaceNVMe.h"
#include "../ssd/Host_Interface_Defs.h"
#include "DataCacheBase.h"
#include "../communication/PCIeMessage.h"
#include "../communication/RDMANIC.h"

namespace SplitFTLComponents
{
enum class DPUHostInterface_EventType : int {
	DELAYED_REQUEST_READY = 100,
	WRITE_COMPLETION_COALESCING_TIMEOUT = 101
};

struct DPUWriteCompletionTimerContext
{
	stream_id_type Stream_id;
	uint64_t Generation;
};

class DPUHostInterface : public SSD_Components::HostInterfaceBase
{
	friend class SSD_Components::InputStreamManagerNVMe;
	friend class SSD_Components::RequestFetchUnitNVMe;

public:
	DPUHostInterface(
		const sim_object_id_type &id,
		LHA_type max_logical_sector_address,
		uint16_t submission_queue_depth,
		uint16_t completion_queue_depth,
		unsigned int no_of_input_streams,
		uint16_t queue_fetch_size,
		unsigned int sectors_per_page,
		DataCacheBase *cache,
		bool fdpEnabled,
		sim_time_type request_processing_delay_ns = 0,
		sim_time_type write_request_processing_delay_ns = 0,
		sim_time_type write_completion_coalescing_delay_ns = 0,
		uint16_t write_completion_coalescing_threshold = 0,
		uint16_t write_completion_coalescing_min_in_flight = 2);
	stream_id_type CreateNewStream(
		IOFlowPriorityClass::Priority priority_class,
		LHA_type start_logical_sector_address,
		LHA_type end_logical_sector_address,
		uint64_t submission_queue_base_address,
		uint64_t completion_queue_base_address);
	unsigned int GetSectorsPerPage() const { return sectors_per_page; }
	SSD_Components::InputStreamManagerBase* GetInputStreamManager() { return input_stream_manager; }
	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent *) override;
	uint16_t GetSubmissionQueueDepth();
	uint16_t GetCompletionQueueDepth();
	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter) override;
	static void MessageFromHostWrapper(void* context, Communication_Components::PCIeMessage* message);
	void ProcessMessageFromHost(Communication_Components::PCIeMessage* message);

	bool ShouldDeleteUserRequestAfterCompletion(SSD_Components::UserRequest*) override { return true; }
	bool CanAcceptMoreUserIO() const override;
	sim_time_type GetRequestProcessingDelayNs(SSD_Components::UserRequestType request_type) const override;
	bool ShouldCoalesceWriteCompletion(stream_id_type stream_id, unsigned int in_flight_before_completion) const override;
	void EnqueueWriteCompletion(stream_id_type stream_id, SSD_Components::UserRequest* request) override;

	void SendReadMessageToHost(uint64_t addresss, unsigned int request_read_data_size) override;
	void SendWriteMessageToHost(uint64_t addresss, void* message, unsigned int message_size) override;

	void SetRDMANICForHostMessages(Communication_Components::RDMANIC* nic) { dpu_nic_ = nic; }

private:
	DataCacheBase* dpu_cache_;
	Communication_Components::RDMANIC* dpu_nic_ = nullptr;
	void FetchPendingRequests(stream_id_type streamId) override;
	uint16_t submission_queue_depth, completion_queue_depth;
	unsigned int no_of_input_streams;
	stream_id_type nextStreamForRoundRobin_;
	sim_time_type write_request_processing_delay_ns_;
	sim_time_type write_completion_coalescing_delay_ns_;
	uint16_t write_completion_coalescing_threshold_;
	uint16_t write_completion_coalescing_min_in_flight_;
	std::vector<std::deque<SSD_Components::UserRequest*> > pending_write_completions_;
	std::vector<bool> write_completion_timer_armed_;
	std::vector<uint64_t> write_completion_timer_generation_;
	void FlushWriteCompletions(stream_id_type stream_id);
};
} // namespace SplitFTLComponents

#endif // !DPUHOSTINTERFACE_H
