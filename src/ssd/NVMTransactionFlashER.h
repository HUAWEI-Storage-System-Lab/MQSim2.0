#ifndef NVMTRANSACTIONFLASHER_H
#define NVMTRANSACTIONFLASHER_H

#include <list>
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "NVMTransactionFlash.h"
#include "NVMTransactionFlashWR.h"

namespace SSD_Components
{
	class NVMTransactionFlashER : public NVMTransactionFlash
	{
	public:
		NVMTransactionFlashER(
                Transaction_Source_Type source,
                stream_id_type streamID,
                const NVM::FlashMemory::PhysicalPageAddress& address);
		std::list<NVMTransactionFlashWR *> Page_movement_activities;
	};
}

#endif // !NVMTRANSACTIONFLASHER_H
