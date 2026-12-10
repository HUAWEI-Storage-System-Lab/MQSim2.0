#ifndef NVMTRANSACTIONFLASH_H
#define NVMTRANSACTIONFLASH_H

#include <string>
#include <list>
#include<cstdint>
#include "../sim/Sim_Defs.h"
#include "../sim/SimEvent.h"
#include "../sim/Engine.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/FlashMemory/FlashChip.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "NVMTransaction.h"
#include "UserRequest.h"

namespace SSD_Components
{
	struct UserRequest;

	class NVMTransactionFlash : public NVMTransaction
	{
	public:
		NVMTransactionFlash(
                Transaction_Source_Type source,
                Transaction_Type type,
                stream_id_type stream_id,
                unsigned int data_size_in_byte,
                LPA_type lpa, PPA_type ppa,
                UserRequest* user_request,
                IOFlowPriorityClass::Priority priority_class);
		NVMTransactionFlash(
                Transaction_Source_Type source,
                Transaction_Type type,
                stream_id_type stream_id,
                unsigned int data_size_in_byte,
                LPA_type lpa,
                PPA_type ppa,
                const NVM::FlashMemory::PhysicalPageAddress& address,
                UserRequest* user_request,
                IOFlowPriorityClass::Priority priority_class);

		NVM::FlashMemory::PhysicalPageAddress address;
		LPA_type LPA;
		PPA_type PPA;
		bool suspendRequired;
		bool physicalAddressDetermined;
		// M2.3 Checkpoint 2.  Set at allocation time (where the
		// BlockPoolSlotType targeted by this transaction is already in
		// hand) from that block's own Mode, and carried through to
		// physical dispatch (NVMPHYONFINVDDR2.cpp copies it onto the
		// Flash_Command the same way it already copies address/LPA) --
		// the identical pattern NVMTransactionFlashWR::IsOneShotProgram
		// already uses for a different block-manager-layer property.
		BlockDensityMode Mode = BlockDensityMode::NATIVE;
	private:

	};
}

#endif // !NVMTRANSACTIONFLASH_H
