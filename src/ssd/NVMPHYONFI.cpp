#include "NVMPHYONFI.h"

namespace SSD_Components {
	void NVMPHYONFI::ConnectToTransactionServicedSignal(TransactionServicedHandlerType function, void* context)
	{
		connectedTransactionServicedHandlers.push_back(std::make_pair(context, function));
	}

	/*
	* Different FTL components maybe waiting for a transaction to be finished:
	* HostInterface: For user reads and writes
	* Address_Mapping_Unit: For mapping reads and writes
	* TSU: For the reads that must be finished for partial writes (first read non updated parts of page data and then merge and write them into the new page)
	* GarbageCollector: For gc reads, writes, and erases
	*/
	void NVMPHYONFI::broadcastTransactionServicedSignal(NVMTransactionFlash* transaction)
	{
		for (auto& binding : connectedTransactionServicedHandlers) {
			binding.second(binding.first, transaction);
		}
		delete transaction;//This transaction has been consumed and no more needed
	}

	void NVMPHYONFI::ConnectToChannelIdleSignal(ChannelIdleHandlerType function, void* context)
	{
		connectedChannelIdleHandlers.push_back(std::make_pair(context, function));
	}

	void NVMPHYONFI::broadcastChannelIdleSignal(flash_channel_ID_type channelID)
	{
		for (auto& binding : connectedChannelIdleHandlers) {
			binding.second(binding.first, channelID);
		}
	}

	void NVMPHYONFI::ConnectToChipIdleSignal(ChipIdleHandlerType function, void* context)
	{
		connectedChipIdleHandlers.push_back(std::make_pair(context, function));
	}

	void NVMPHYONFI::broadcastChipIdleSignal(NVM::FlashMemory::FlashChip* chip)
	{
		for (auto& binding : connectedChipIdleHandlers) {
			binding.second(binding.first, chip);
		}
	}

	bool NVMPHYONFI::HasOutstandingPhysicalCommands()
	{
		for (unsigned int ch = 0; ch < channel_count; ch++) {
			if (GetChannelStatus(ch) != BusChannelStatus::IDLE) {
				return true;
			}
			for (unsigned int c = 0; c < chipsPerChannel; c++) {
				NVM::FlashMemory::FlashChip* chip = GetChip(ch, c);
				if (GetChipStatus(chip) != ChipStatus::IDLE || HasSuspendedCommand(chip)) {
					return true;
				}
			}
		}
		return false;
	}
}