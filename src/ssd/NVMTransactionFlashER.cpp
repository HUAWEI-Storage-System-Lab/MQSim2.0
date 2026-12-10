#include "NVMTransactionFlashER.h"


namespace SSD_Components
{
	NVMTransactionFlashER::NVMTransactionFlashER(
            Transaction_Source_Type source,
            stream_id_type streamID,
            const NVM::FlashMemory::PhysicalPageAddress& address)
            : NVMTransactionFlash(
                    source,
                    Transaction_Type::ERASE,
                    streamID,
                    0,
                    NO_LPA,
                    NO_PPA,
                    address,
                    nullptr,
                    IOFlowPriorityClass::UNDEFINED)
	{
	}
}