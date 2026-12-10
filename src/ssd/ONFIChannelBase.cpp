#include "ONFIChannelBase.h"


namespace SSD_Components
{
	ONFIChannelBase::ONFIChannelBase(flash_channel_ID_type channelID, unsigned int chipCount, NVM::FlashMemory::FlashChip** flashChips, ONFI_Protocol type,
		unsigned int channelWidth, const ONFIConventionalTimingProfile& timing,
		unsigned int dieCountPerChip, bool enableSCA, const SCATimingProfile* scaTiming)
		: ChannelID(channelID), Chips(flashChips), Type(type),
		  ScaArbiter(enableSCA ? new SCAChannelArbiter(chipCount, dieCountPerChip) : nullptr),
		  ScaTiming((enableSCA && scaTiming != nullptr) ? new SCATimingProfile(*scaTiming) : nullptr),
		  ChannelWidth(channelWidth), Timing(timing),
		  status(BusChannelStatus::IDLE),
		  current_active_chip(nullptr), chip_count(chipCount)
	{
	}

	ONFIChannelBase::~ONFIChannelBase()
	{
		for (unsigned int chip_id = 0; chip_id < chip_count; chip_id++) {
			delete Chips[chip_id];
		}
		delete[] Chips;
		delete ScaArbiter;
		delete ScaTiming;
	}
}
