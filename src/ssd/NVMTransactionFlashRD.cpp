#include "NVMTransactionFlashRD.h"
#include "../nvm_chip/NVM_Types.h"

namespace SSD_Components
{
	NVMTransactionFlashRD::NVMTransactionFlashRD(
            Transaction_Source_Type source,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            SSD_Components::UserRequest* related_user_IO_request,
            NVM::memory_content_type content,
            NVMTransactionFlashWR* related_write,
            page_status_type read_sectors_bitmap,
            data_timestamp_type data_timestamp)
            : NVMTransactionFlash(source, Transaction_Type::READ, stream_id, data_size_in_byte, lpa, ppa, related_user_IO_request, IOFlowPriorityClass::UNDEFINED),
              Content(content),
              RelatedWrite(related_write),
              read_sectors_bitmap(read_sectors_bitmap),
              DataTimeStamp(data_timestamp)
	{
	}

	NVMTransactionFlashRD::NVMTransactionFlashRD(
            Transaction_Source_Type source,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            const NVM::FlashMemory::PhysicalPageAddress& address,
            SSD_Components::UserRequest* related_user_IO_request,
            NVM::memory_content_type content,
            NVMTransactionFlashWR* related_write,
            page_status_type read_sectors_bitmap,
            data_timestamp_type data_timestamp)
            : NVMTransactionFlash(source, Transaction_Type::READ, stream_id, data_size_in_byte, lpa, ppa, address, related_user_IO_request, IOFlowPriorityClass::UNDEFINED),
              Content(content),
              RelatedWrite(related_write),
              read_sectors_bitmap(read_sectors_bitmap),
              DataTimeStamp(data_timestamp)
	{
	}

	NVMTransactionFlashRD::NVMTransactionFlashRD(
            Transaction_Source_Type source,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            SSD_Components::UserRequest* related_user_IO_request,
            IOFlowPriorityClass::Priority priority_class,
            NVM::memory_content_type content,
            page_status_type read_sectors_bitmap,
            data_timestamp_type data_timestamp)
            : NVMTransactionFlash(source, Transaction_Type::READ, stream_id, data_size_in_byte, lpa, ppa, related_user_IO_request, priority_class),
              Content(content),
              RelatedWrite(nullptr),
              read_sectors_bitmap(read_sectors_bitmap),
              DataTimeStamp(data_timestamp)
	{
	}

	NVMTransactionFlashRD::NVMTransactionFlashRD(
            Transaction_Source_Type source,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            SSD_Components::UserRequest* related_user_IO_request,
            NVM::memory_content_type content,
            page_status_type read_sectors_bitmap,
            data_timestamp_type data_timestamp)
            : NVMTransactionFlash(source, Transaction_Type::READ, stream_id, data_size_in_byte, lpa, ppa, related_user_IO_request, IOFlowPriorityClass::UNDEFINED),
              Content(content),
              RelatedWrite(nullptr),
              read_sectors_bitmap(read_sectors_bitmap),
              DataTimeStamp(data_timestamp)
	{
	}
}