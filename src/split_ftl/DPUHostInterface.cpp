#include <stdexcept>
#include <cstdint>
#include "../sim/Engine.h"
#include "DPUHostInterface.h"
#include "../ssd/HostInterfaceNVMe.h"
#include "../communication/CommunicationDefinitions.h"
#include "DataCacheBase.h"
#include "../communication/PCIeMessage.h"
#include "../communication/RDMANIC.h"

namespace SplitFTLComponents
{
DPUHostInterface::DPUHostInterface(
	const sim_object_id_type &id,
	LHA_type max_logical_sector_address,
	uint16_t submission_queue_depth,
	uint16_t completion_queue_depth,
	unsigned int no_of_input_streams,
	uint16_t queue_fetch_size,
	unsigned int sectors_per_page,
	DataCacheBase *cache,
	bool fdpEnabled,
	sim_time_type request_processing_delay_ns,
	sim_time_type write_request_processing_delay_ns,
	sim_time_type write_completion_coalescing_delay_ns,
	uint16_t write_completion_coalescing_threshold,
	uint16_t write_completion_coalescing_min_in_flight)
	: SSD_Components::HostInterfaceBase(id, HostInterface_Types::NVME, max_logical_sector_address, sectors_per_page, nullptr, request_processing_delay_ns),
	  dpu_cache_(cache),
	  submission_queue_depth(submission_queue_depth),
	  completion_queue_depth(completion_queue_depth),
	  no_of_input_streams(no_of_input_streams),
	  nextStreamForRoundRobin_(0),
	  write_request_processing_delay_ns_(write_request_processing_delay_ns),
	  write_completion_coalescing_delay_ns_(write_completion_coalescing_delay_ns),
	  write_completion_coalescing_threshold_(write_completion_coalescing_threshold),
	  write_completion_coalescing_min_in_flight_(write_completion_coalescing_min_in_flight),
	  pending_write_completions_(no_of_input_streams),
	  write_completion_timer_armed_(no_of_input_streams, false),
	  write_completion_timer_generation_(no_of_input_streams, 0)
{
	this->input_stream_manager = new SSD_Components::InputStreamManagerNVMe(this, queue_fetch_size, fdpEnabled);
	this->request_fetch_unit = new SSD_Components::RequestFetchUnitNVMe(this);
}

stream_id_type DPUHostInterface::CreateNewStream(IOFlowPriorityClass::Priority priority_class,
	LHA_type start_logical_sector_address,
	LHA_type end_logical_sector_address,
	uint64_t submission_queue_base_address,
	uint64_t completion_queue_base_address)
{
	return ((SSD_Components::InputStreamManagerNVMe *)input_stream_manager)->CreateNewStream(priority_class, start_logical_sector_address, end_logical_sector_address, submission_queue_base_address, submission_queue_depth, completion_queue_base_address, completion_queue_depth);
}

void DPUHostInterface::ValidateSimulationConfig()
{
	SSD_Components::HostInterfaceBase::ValidateSimulationConfig();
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
		throw std::logic_error("NVMe-oF write completion coalescing delay and threshold must both be zero or both be non-zero");
	}
	if (write_completion_coalescing_threshold_ >= completion_queue_depth)
	{
		throw std::logic_error("NVMe-oF write completion coalescing threshold must be smaller than the completion queue depth");
	}
	if (write_completion_coalescing_min_in_flight_ == 0)
	{
		throw std::logic_error("NVMe-oF write completion coalescing minimum in-flight count must be non-zero");
	}
}

void DPUHostInterface::StartSimulation()
{
}

void DPUHostInterface::ExecuteSimulatorEvent(MQSimEngine::SimEvent *event)
{
	// HostInterfaceNVMe_EventType::DELAYED_REQUEST_READY and DPUHostInterface_EventType::DELAYED_REQUEST_READY both have value 100
	if (event->Type == static_cast<int>(DPUHostInterface_EventType::DELAYED_REQUEST_READY)) {
		SSD_Components::UserRequest* pl = static_cast<SSD_Components::UserRequest*>(event->Parameters);
		((SSD_Components::InputStreamManagerNVMe *)input_stream_manager)->HandleNewArrivedRequest(pl);
	} else if (event->Type == static_cast<int>(DPUHostInterface_EventType::WRITE_COMPLETION_COALESCING_TIMEOUT)) {
		DPUWriteCompletionTimerContext* context = static_cast<DPUWriteCompletionTimerContext*>(event->Parameters);
		const stream_id_type stream_id = context->Stream_id;
		if (stream_id < write_completion_timer_armed_.size()
			&& write_completion_timer_armed_[stream_id]
			&& context->Generation == write_completion_timer_generation_[stream_id]) {
			FlushWriteCompletions(stream_id);
		}
		delete context;
	}
}

sim_time_type DPUHostInterface::GetRequestProcessingDelayNs(
	SSD_Components::UserRequestType request_type) const
{
	return request_type == SSD_Components::UserRequestType::WRITE
		? write_request_processing_delay_ns_
		: request_processing_delay_ns_;
}

bool DPUHostInterface::ShouldCoalesceWriteCompletion(
	stream_id_type stream_id,
	unsigned int in_flight_before_completion) const
{
	return write_completion_coalescing_delay_ns_ > 0
		&& write_completion_coalescing_threshold_ > 0
		&& (in_flight_before_completion >= write_completion_coalescing_min_in_flight_
			|| write_completion_timer_armed_[stream_id]);
}

void DPUHostInterface::EnqueueWriteCompletion(
	stream_id_type stream_id,
	SSD_Components::UserRequest* request)
{
	std::deque<SSD_Components::UserRequest*>& pending = pending_write_completions_[stream_id];
	pending.push_back(request);
	if (!write_completion_timer_armed_[stream_id]) {
		write_completion_timer_armed_[stream_id] = true;
		const uint64_t generation = ++write_completion_timer_generation_[stream_id];
		auto* context = new DPUWriteCompletionTimerContext{stream_id, generation};
		Simulator->RegisterSimEvent(
			Simulator->Time() + write_completion_coalescing_delay_ns_,
			this,
			context,
			static_cast<int>(DPUHostInterface_EventType::WRITE_COMPLETION_COALESCING_TIMEOUT));
	}
	if (pending.size() >= write_completion_coalescing_threshold_) {
		FlushWriteCompletions(stream_id);
	}
}

void DPUHostInterface::FlushWriteCompletions(stream_id_type stream_id)
{
	write_completion_timer_armed_[stream_id] = false;
	++write_completion_timer_generation_[stream_id];
	auto* manager = static_cast<SSD_Components::InputStreamManagerNVMe*>(input_stream_manager);
	std::deque<SSD_Components::UserRequest*>& pending = pending_write_completions_[stream_id];
	while (!pending.empty()) {
		SSD_Components::UserRequest* request = pending.front();
		pending.pop_front();
		manager->CompleteRequestToHost(request);
	}
}

void DPUHostInterface::FetchPendingRequests(stream_id_type)
{
	SSD_Components::InputStreamManagerNVMe* mgr = static_cast<SSD_Components::InputStreamManagerNVMe*>(input_stream_manager);
	if (!mgr->HasPendingStream())
		return;

	stream_id_type stream_id = mgr->GetNextPendingStream();
	SSD_Components::InputStreamNVMe* stream = static_cast<SSD_Components::InputStreamNVMe*>(input_stream_manager->GetInputStream(stream_id));
	if (stream->Submission_head != stream->Submission_tail
		&& stream->InProgressRequests < mgr->Queue_fetch_size
		&& CanAcceptMoreUserIO()) {
		mgr->RemoveNextPendingStream();
		request_fetch_unit->FetchNextRequest(stream_id);
		stream->InProgressRequests++;
		stream->Submission_head++;
		if (stream->Submission_head == stream->Submission_queue_size) {
			stream->Submission_head = 0;
		}
		return;
	}
}

uint16_t DPUHostInterface::GetSubmissionQueueDepth()
{
	return submission_queue_depth;
}

uint16_t DPUHostInterface::GetCompletionQueueDepth()
{
	return completion_queue_depth;
}

bool DPUHostInterface::CanAcceptMoreUserIO() const
{
	return dpu_cache_ != nullptr ? dpu_cache_->CanAcceptMoreUserIO() : true;
}

void DPUHostInterface::SendReadMessageToHost(uint64_t address, unsigned int request_read_data_size)
{
	if (dpu_nic_ == nullptr)
		return;
	Communication_Components::PCIeMessage* pcie_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST,
		0,
		Communication_Components::PCIe_Message_Type::READ_REQ,
		(void*)(intptr_t)request_read_data_size,
		sizeof(request_read_data_size),
		address);
	dpu_nic_->ConsumePcieMessage(pcie_message);
}

void DPUHostInterface::SendWriteMessageToHost(uint64_t address, void* message, unsigned int message_size)
{
	if (dpu_nic_ == nullptr)
		return;
	Communication_Components::PCIeMessage* pcie_message = new Communication_Components::PCIeMessage(
		Communication_Components::PCIe_Destination_Type::HOST,
		0,
		Communication_Components::PCIe_Message_Type::WRITE_REQ,
		nullptr,
		0,
		address);
	COPYDATA(pcie_message->Payload, message, message_size);
	pcie_message->PayloadSize = message_size;
	dpu_nic_->ConsumePcieMessage(pcie_message);
}

void DPUHostInterface::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
	std::string tmp = name_prefix + ".HostInterface";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "Name";
	std::string val = ID();
	xmlwriter.WriteAttributeString(attr, val);

	/* The DPU's OWN consumer window, so that "the frontend uses the DPU value and
	 * the backends use the SSD value" is observable rather than inferred.  Emitted
	 * only here: the shared HostInterfaceNVMe reporter is left alone because its
	 * output is part of the frozen single-SSD characterization. */
	attr = "Queue_Fetch_Size";
	val = std::to_string(((SSD_Components::InputStreamManagerNVMe*)input_stream_manager)->Queue_fetch_size);
	xmlwriter.WriteAttributeString(attr, val);

	// Report the streams this interface HAS, in registration order; see the note
	// on HostInterfaceNVMe::RegisteredStreamCount.
	const unsigned int registered_streams = input_stream_manager == nullptr ? 0u
		: (unsigned int)input_stream_manager->GetInputStreamCount();
	for (unsigned int stream_id = 0; stream_id < registered_streams; stream_id++)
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

		xmlwriter.WriteCloseTag();
	}
	xmlwriter.WriteCloseTag();
}

void DPUHostInterface::MessageFromHostWrapper(void* context, Communication_Components::PCIeMessage* message)
{
	static_cast<DPUHostInterface*>(context)->ProcessMessageFromHost(message);
}

void DPUHostInterface::ProcessMessageFromHost(Communication_Components::PCIeMessage* message)
{
	if (message->Type == Communication_Components::PCIe_Message_Type::READ_COMP) {
		request_fetch_unit->ProcessPcieReadMessage(message->Address, message->Payload, message->PayloadSize);
	} else {
		request_fetch_unit->ProcessPcieWriteMessage(message->Address, message->Payload, message->PayloadSize);
	}
	delete message;
}

} // namespace SplitFTLComponents
