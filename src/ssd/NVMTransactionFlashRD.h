#ifndef NVMTRANSACTIONFLASHRD_H
#define NVMTRANSACTIONFLASHRD_H

#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "NVMTransactionFlash.h"


namespace SSD_Components
{
	class NVMTransactionFlashWR;
	class NVMTransactionFlashRD : public NVMTransactionFlash
	{
	public:
		NVMTransactionFlashRD(
                Transaction_Source_Type source,
                stream_id_type stream_id,
                unsigned int data_size_in_byte,
                LPA_type lpa,
                PPA_type ppa,
                SSD_Components::UserRequest* related_user_IO_request,
                NVM::memory_content_type content,
                NVMTransactionFlashWR* related_write,
                page_status_type read_sectors_bitmap,
                data_timestamp_type data_timestamp);
		NVMTransactionFlashRD(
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
                data_timestamp_type data_timestamp);
		NVMTransactionFlashRD(
                Transaction_Source_Type source,
                stream_id_type stream_id,
                unsigned int data_size_in_byte,
                LPA_type lpa,
                PPA_type ppa,
                SSD_Components::UserRequest* related_user_IO_request,
                IOFlowPriorityClass::Priority priority_class,
                NVM::memory_content_type content,
                page_status_type read_sectors_bitmap,
                data_timestamp_type data_timestamp);
		NVMTransactionFlashRD(
                Transaction_Source_Type source,
                stream_id_type stream_id,
                unsigned int data_size_in_byte,
                LPA_type lpa,
                PPA_type ppa,
                SSD_Components::UserRequest* related_user_IO_request,
                NVM::memory_content_type content,
                page_status_type read_sectors_bitmap,
                data_timestamp_type data_timestamp);
		NVM::memory_content_type Content; //The content of this transaction
		NVMTransactionFlashWR* RelatedWrite;		//Is this read request related to another write request and provides update data (for partial page write)
		page_status_type read_sectors_bitmap;
		data_timestamp_type DataTimeStamp;
	};
}

#endif // !NVMTRANSACTIONFLASHRD_H
