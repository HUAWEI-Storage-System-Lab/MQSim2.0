#ifndef NVMPHYONFI_H
#define NVMPHYONFI_H

#include <vector>
#include "../nvm_chip/FlashMemory/Flash_Command.h"
#include "../nvm_chip/FlashMemory/FlashChip.h"
#include "NVMTransactionFlash.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "NVMTransactionFlashER.h"
#include "NVMPHYBase.h"
#include "ONFIChannelBase.h"


namespace SSD_Components
{
	enum class ChipStatus { IDLE, CMD_IN, CMD_DATA_IN, DATA_OUT, READING, WRITING, ERASING, WAIT_FOR_DATA_OUT, WAIT_FOR_COPYBACK_CMD };
	
	class NVMPHYONFI : public NVMPHYBase
	{
	public:
		NVMPHYONFI(sim_object_id_type id,
			unsigned int ChannelCount, unsigned int chipsPerChannel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie)
			: NVMPHYBase(id),
			channel_count(ChannelCount), chipsPerChannel(chipsPerChannel), die_no_per_chip(DieNoPerChip), plane_no_per_die(PlaneNoPerDie){}
		~NVMPHYONFI() override = default;

		virtual BusChannelStatus GetChannelStatus(flash_channel_ID_type) = 0;
		virtual NVM::FlashMemory::FlashChip* GetChip(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id) = 0;
		virtual LPA_type GetMetadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id) = 0;//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		virtual bool HasSuspendedCommand(NVM::FlashMemory::FlashChip* chip) = 0;
		virtual ChipStatus GetChipStatus(NVM::FlashMemory::FlashChip* chip) = 0;
		/// True when a command addressed to this die would be accepted right now.
		/// SendCommandToChip rejects a command for a die that is already executing
		/// one, so a scheduler that must re-check availability after having done
		/// work that can issue commands needs to ask at die granularity: chip
		/// status is chip-wide and says nothing about which die is taken.
		virtual bool IsDieAvailable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID) = 0;
		virtual bool IsDieSuspendable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID) = 0;
		virtual sim_time_type ExpectedFinishTime(NVM::FlashMemory::FlashChip* chip) = 0;
		/// Provides communication between controller and NVM chips for a simple read/write/erase command.
		virtual void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) = 0;
		virtual void ChangeFlashPageStatusForPreconditioning(const NVM::FlashMemory::PhysicalPageAddress& page_address, const LPA_type lpa) = 0;

		// Every handler is registered together with the instance it belongs to and
		// is invoked with that instance.  A handler must never recover its owner
		// from a static pointer: one controller exists per SSD device, so a static
		// pointer names whichever device was constructed last and delivers every
		// device's signals to that one.
		typedef void(*TransactionServicedHandlerType) (void* context, NVMTransactionFlash*);
		void ConnectToTransactionServicedSignal(TransactionServicedHandlerType, void* context);
		typedef void(*ChannelIdleHandlerType) (void* context, flash_channel_ID_type);
		void ConnectToChannelIdleSignal(ChannelIdleHandlerType, void* context);
		typedef void(*ChipIdleHandlerType) (void* context, NVM::FlashMemory::FlashChip*);
		void ConnectToChipIdleSignal(ChipIdleHandlerType, void* context);

		/* Stage B2 physical-quiescence barrier.  True iff any channel/chip is
		 * not IDLE, or any chip has a suspended command -- the latter check is
		 * essential: PrepareSuspend() sets a die's own Free flag back to true,
		 * so a suspended-but-still-outstanding command would otherwise look
		 * idle. Implemented once here in terms of the existing pure-virtual
		 * interface (GetChip/GetChannelStatus/GetChipStatus/HasSuspendedCommand)
		 * rather than per NVMPHYONFI subclass, so it needs no override and adds
		 * no new virtual dispatch. Read-only; calls no SendCommandToChip. */
		bool HasOutstandingPhysicalCommands();
	protected:
		unsigned int channel_count;
		unsigned int chipsPerChannel;
		unsigned int die_no_per_chip;
		unsigned int plane_no_per_die;
		std::vector<std::pair<void*, TransactionServicedHandlerType> > connectedTransactionServicedHandlers;
		void broadcastTransactionServicedSignal(NVMTransactionFlash* transaction);
		std::vector<std::pair<void*, ChannelIdleHandlerType> > connectedChannelIdleHandlers;
		void broadcastChannelIdleSignal(flash_channel_ID_type);
		std::vector<std::pair<void*, ChipIdleHandlerType> > connectedChipIdleHandlers;
		void broadcastChipIdleSignal(NVM::FlashMemory::FlashChip* chip);
	};
}


#endif // !NVMPHYONFI_H
