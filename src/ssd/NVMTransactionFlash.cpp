#include "NVMTransactionFlash.h"


namespace SSD_Components
{
	NVMTransactionFlash::NVMTransactionFlash(
            Transaction_Source_Type source,
            Transaction_Type type,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            UserRequest* user_request,
            IOFlowPriorityClass::Priority priority_class)
            : NVMTransaction(stream_id, source, type, data_size_in_byte, user_request, priority_class),
              LPA(lpa),
              PPA(ppa),
              suspendRequired(false),
              physicalAddressDetermined(false)
	{
	}
	
	NVMTransactionFlash::NVMTransactionFlash(
            Transaction_Source_Type source,
            Transaction_Type type,
            stream_id_type stream_id,
            unsigned int data_size_in_byte,
            LPA_type lpa,
            PPA_type ppa,
            const NVM::FlashMemory::PhysicalPageAddress& address,
            UserRequest* user_request,
            IOFlowPriorityClass::Priority priority_class)
            : NVMTransaction(stream_id, source, type, data_size_in_byte, user_request, priority_class),
              address(address),
              LPA(lpa),
              PPA(ppa),
              suspendRequired(false),
              physicalAddressDetermined(false)
	{
	}
}
