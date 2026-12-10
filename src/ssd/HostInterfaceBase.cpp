#include "HostInterfaceBase.h"
#include "DataCacheManagerBase.h"
#include "../communication/PCIeMessage.h"

namespace SSD_Components
{
	InputStreamBase::InputStreamBase() :
		STAT_number_of_read_requests(0), STAT_number_of_write_requests(0),
		STAT_number_of_read_transactions(0), STAT_number_of_write_transactions(0),
		STAT_sum_of_read_transactions_execution_time(0), STAT_sum_of_read_transactions_transfer_time(0), STAT_sum_of_read_transactions_waiting_time(0),
		STAT_sum_of_write_transactions_execution_time(0), STAT_sum_of_write_transactions_transfer_time(0), STAT_sum_of_write_transactions_waiting_time(0),
		STAT_number_of_read_requests_completed(0), STAT_number_of_write_requests_completed(0),
		STAT_bytes_serviced_read(0), STAT_bytes_serviced_write(0)
	{}
	
	InputStreamManagerBase::~InputStreamManagerBase()
	{
		for (auto &stream : input_streams) {
			delete stream;
		}
	}

	InputStreamBase::~InputStreamBase()
	{
	}

	RequestFetchUnitBase::~RequestFetchUnitBase()
	{
		for (auto &dma_info : dma_list) {
			delete dma_info;
		}
	}

	HostInterfaceBase::HostInterfaceBase(const sim_object_id_type& id,
		HostInterface_Types type,
		LHA_type max_logical_sector_address,
		unsigned int sectors_per_page, 
		DataCacheManagerBase* cache,
		sim_time_type request_processing_delay_ns)
		: MQSimEngine::SimObject(id),
			type(type),
			max_logical_sector_address(max_logical_sector_address), 
			sectors_per_page(sectors_per_page),
			cache(cache),
			request_processing_delay_ns_(request_processing_delay_ns)
	{
	}
	
	HostInterfaceBase::~HostInterfaceBase()
	{
		delete input_stream_manager;
		delete request_fetch_unit;
	}

	void HostInterfaceBase::SetupTriggers()
	{
		SimObject::SetupTriggers();
	}

	void HostInterfaceBase::ValidateSimulationConfig()
	{
	}

	void HostInterfaceBase::SendReadMessageToHost(uint64_t addresss, unsigned int request_read_data_size)
	{
		Communication_Components::PCIeMessage* pcie_message = new Communication_Components::PCIeMessage(
			Communication_Components::PCIe_Destination_Type::HOST,
			0,
			Communication_Components::PCIe_Message_Type::READ_REQ,
			(void*)(intptr_t)request_read_data_size,
			sizeof(request_read_data_size),
			addresss,
			pcieDeviceId_);
		pcieSwitch_->DeliverToHost(pcie_message);
	}

	void HostInterfaceBase::SendWriteMessageToHost(uint64_t addresss, void* message, unsigned int message_size)
	{
		Communication_Components::PCIeMessage* pcie_message = new Communication_Components::PCIeMessage(
			Communication_Components::PCIe_Destination_Type::HOST,
			0,
			Communication_Components::PCIe_Message_Type::WRITE_REQ,
			nullptr,
			0,
			addresss,
			pcieDeviceId_);
		COPYDATA(pcie_message->Payload, message, message_size);
		pcie_message->PayloadSize = message_size;
		
		pcieSwitch_->DeliverToHost(pcie_message);
	}

	void HostInterfaceBase::AttachDeviceToPCIe(Communication_Components::PCIeSwitch* pcieSwitch, uint16_t pcieDeviceId)
	{
		this->pcieSwitch_ = pcieSwitch;
		this->pcieDeviceId_ = pcieDeviceId;
	}

	LHA_type HostInterfaceBase::GetMaxLogicalSectorAddress()
	{
		return max_logical_sector_address;
	}

	unsigned int HostInterfaceBase::GetNoOfLHAsInAnNVMWriteUnit()
	{
		return sectors_per_page;
	}

	bool HostInterfaceBase::CanAcceptMoreUserIO() const
	{
		return cache != nullptr ? cache->CanAcceptMoreUserIO() : true;
	}

	InputStreamManagerBase::InputStreamManagerBase(HostInterfaceBase* host_interface) :
		host_interface(host_interface)
	{
	}

	void InputStreamManagerBase::UpdateTransactionStatistics(NVMTransaction* transaction)
	{
		/* Q-08.  `statExecutionTime` is ASSIGNED, not accumulated, so unlike N-36's
		 * `statTransferTime` it keeps `INVALID_TIME` as a sentinel meaning "no
		 * execution time has been recorded for this transaction".  That initializer is
		 * deliberate and stays; see NVMTransaction.h and the N-36 unit oracle.
		 *
		 * Reaching HERE with the sentinel is an INVARIANT VIOLATION, not a legitimate
		 * "it never executed" case.  This function has exactly one caller --
		 * `DataCacheManagerBase::broadcastUserMemoryTransactionServicedSignal`, itself
		 * reached only from the cache managers' PHY-serviced handler and only for
		 * USERIO transactions -- and every PHY command path assigns the field before
		 * the transaction can be serviced: READ_CMD_ADDR_TRANSFERRED,
		 * ERASE_SETUP_COMPLETED and PROGRAM_CMD_ADDR_DATA_TRANSFERRED /
		 * PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED, each looping over the whole active
		 * bundle.  A transaction that never reached the PHY -- a cache hit, say --
		 * never reaches this function at all.  Roughly 9400 consumed transactions
		 * across caching-off, write-caching, advanced write-read-caching, free-block
		 * pressure and forced suspension configurations produced zero arrivals here
		 * with the sentinel still set.
		 *
		 * So the correct response is to SAY SO, not to substitute a value.  Every
		 * statistic below decomposes a transaction's turnaround as
		 *
		 *     turnaround = execution + transfer + waiting
		 *
		 * and quietly treating an unrecorded execution time as zero would put a
		 * plausible number into a reported average while hiding a missing producer
		 * assignment -- the subtraction would also wrap modulo 2^64 if the sentinel
		 * were used directly, which is how this was found.  Checking the invariant
		 * once, here, covers all four uses below. */
		if (transaction->statExecutionTime == INVALID_TIME) {
			PRINT_ERROR("Transaction statistics were requested for a "
				<< (transaction->type == Transaction_Type::READ ? "read" : "write")
				<< " transaction of stream " << transaction->Stream_id
				<< " whose execution time was never recorded. Every path that services a "
				<< "transaction through the flash PHY assigns it before completion, so this "
				<< "transaction reached the host interface without executing, or a producer "
				<< "stopped assigning it. Its execution and waiting times cannot be computed.")
		}
		const sim_time_type execution_time = transaction->statExecutionTime;
		switch (transaction->type)
		{
			case Transaction_Type::READ:
				this->input_streams[transaction->Stream_id]->STAT_sum_of_read_transactions_execution_time += execution_time;
				this->input_streams[transaction->Stream_id]->STAT_sum_of_read_transactions_transfer_time += transaction->statTransferTime;
				this->input_streams[transaction->Stream_id]->STAT_sum_of_read_transactions_waiting_time += (Simulator->Time() - transaction->issueTime) - execution_time - transaction->statTransferTime;
				break;
			case Transaction_Type::WRITE:
				this->input_streams[transaction->Stream_id]->STAT_sum_of_write_transactions_execution_time += execution_time;
				this->input_streams[transaction->Stream_id]->STAT_sum_of_write_transactions_transfer_time += transaction->statTransferTime;
				this->input_streams[transaction->Stream_id]->STAT_sum_of_write_transactions_waiting_time += (Simulator->Time() - transaction->issueTime) - execution_time - transaction->statTransferTime;
				break;
			default:
				break;
		}
	}

	uint32_t InputStreamManagerBase::GetAverageReadTransactionTurnaroundTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_read_transactions == 0) {
			return 0;
		}
		return (uint32_t)((input_streams[stream_id]->STAT_sum_of_read_transactions_execution_time + input_streams[stream_id]->STAT_sum_of_read_transactions_transfer_time + input_streams[stream_id]->STAT_sum_of_read_transactions_waiting_time)
			/ input_streams[stream_id]->STAT_number_of_read_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageReadTransactionExecutionTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_read_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_read_transactions_execution_time / input_streams[stream_id]->STAT_number_of_read_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageReadTransactionTransferTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_read_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_read_transactions_transfer_time / input_streams[stream_id]->STAT_number_of_read_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageReadTransactionWaitingTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_read_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_read_transactions_waiting_time / input_streams[stream_id]->STAT_number_of_read_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageWriteTransactionTurnaroundTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_write_transactions == 0) {
			return 0;
		}
		return (uint32_t)((input_streams[stream_id]->STAT_sum_of_write_transactions_execution_time + input_streams[stream_id]->STAT_sum_of_write_transactions_transfer_time + input_streams[stream_id]->STAT_sum_of_write_transactions_waiting_time)
			/ input_streams[stream_id]->STAT_number_of_write_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageWriteTransactionExecutionTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_write_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_write_transactions_execution_time / input_streams[stream_id]->STAT_number_of_write_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageWriteTransactionTransferTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_write_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_write_transactions_transfer_time / input_streams[stream_id]->STAT_number_of_write_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}

	uint32_t InputStreamManagerBase::GetAverageWriteTransactionWaitingTime(stream_id_type stream_id)//in microseconds
	{
		if (input_streams[stream_id]->STAT_number_of_write_transactions == 0) {
			return 0;
		}
		return (uint32_t)(input_streams[stream_id]->STAT_sum_of_write_transactions_waiting_time / input_streams[stream_id]->STAT_number_of_write_transactions / SIM_TIME_TO_MICROSECONDS_COEFF);
	}
	
	RequestFetchUnitBase::RequestFetchUnitBase(HostInterfaceBase* host_interface) :
		host_interface(host_interface)
	{
	}
}