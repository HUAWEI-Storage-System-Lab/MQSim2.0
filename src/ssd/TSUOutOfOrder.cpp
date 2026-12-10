#include "TSUOutOfOrder.h"
#include "../nvm_chip/FlashMemory/FlashParameterSet.h"
#include "DeviceParameterSet.h"
#include "SSD_Defs.h"

namespace SSD_Components
{

TSUOutOfOrder::TSUOutOfOrder(const sim_object_id_type &id,
	FTL *ftl,
	NVMPHYONFINVDDR2 *NVMController,
	/* Confirmed genuinely unused, not a hidden multi-device bug --
	 * FlashParameterSet::Flash_Technology (which the TSUBase base-class
	 * constructor below reads directly) is `static`, so this parameter
	 * and that read are always the same underlying storage: there is
	 * only ever one flash technology value for the whole process,
	 * regardless of how many devices exist, and every caller passes
	 * that same static's own current value here. */
	Flash_Technology_Type /*flashTechnology*/,
	unsigned int ChannelCount,
	unsigned int chipsPerChannel,
	unsigned int DieNoPerChip,
	unsigned int PlaneNoPerDie,
	sim_time_type WriteReasonableSuspensionTimeForRead,
	sim_time_type EraseReasonableSuspensionTimeForRead,
	sim_time_type EraseReasonableSuspensionTimeForWrite,
	bool eraseSuspensionEnabled,
	bool programSuspensionEnabled,
	bool oneShotProgrammingEnabled)
	: TSUBase(id,
		ftl,
		NVMController,
		Flash_Scheduling_Type::OUT_OF_ORDER,
		FlashParameterSet::Flash_Technology,
		ChannelCount,
		chipsPerChannel,
		DieNoPerChip,
		PlaneNoPerDie,
		eraseSuspensionEnabled,
		programSuspensionEnabled,
		oneShotProgrammingEnabled,
		WriteReasonableSuspensionTimeForRead,
		EraseReasonableSuspensionTimeForRead,
		EraseReasonableSuspensionTimeForWrite)
{
	UserReadTRQueue = new Flash_Transaction_Queue *[channel_count];
	UserWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
	GCReadTRQueue = new Flash_Transaction_Queue *[channel_count];
	GCWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
	GCEraseTRQueue = new Flash_Transaction_Queue *[channel_count];
	MappingReadTRQueue = new Flash_Transaction_Queue *[channel_count];
	MappingWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		UserReadTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		UserWriteTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		GCReadTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		GCWriteTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		GCEraseTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		MappingReadTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		MappingWriteTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			UserReadTRQueue[channelID][chip_cntr].SetId("User_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			UserWriteTRQueue[channelID][chip_cntr].SetId("User_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			GCReadTRQueue[channelID][chip_cntr].SetId("GC_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			MappingReadTRQueue[channelID][chip_cntr].SetId("Mapping_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			MappingWriteTRQueue[channelID][chip_cntr].SetId("Mapping_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			GCWriteTRQueue[channelID][chip_cntr].SetId("GC_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
			GCEraseTRQueue[channelID][chip_cntr].SetId("GC_Erase_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chip_cntr));
		}
	}
}

TSUOutOfOrder::~TSUOutOfOrder()
{
	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		delete[] UserReadTRQueue[channelID];
		delete[] UserWriteTRQueue[channelID];
		delete[] GCReadTRQueue[channelID];
		delete[] GCWriteTRQueue[channelID];
		delete[] GCEraseTRQueue[channelID];
		delete[] MappingReadTRQueue[channelID];
		delete[] MappingWriteTRQueue[channelID];
	}
	delete[] UserReadTRQueue;
	delete[] UserWriteTRQueue;
	delete[] GCReadTRQueue;
	delete[] GCWriteTRQueue;
	delete[] GCEraseTRQueue;
	delete[] MappingReadTRQueue;
	delete[] MappingWriteTRQueue;
}

void TSUOutOfOrder::StartSimulation()
{
}

void TSUOutOfOrder::ValidateSimulationConfig()
{
}

unsigned int TSUOutOfOrder::GetTotalUserQueueDepthInSectors() const
{
	unsigned int total = 0;
	for (unsigned int ch = 0; ch < channel_count; ch++) {
		for (unsigned int c = 0; c < chipsPerChannel; c++) {
			for (auto* tr : UserReadTRQueue[ch][c]) {
				total += (tr->dataAndMetadataSizeInByte + SECTOR_SIZE_IN_BYTE - 1) / SECTOR_SIZE_IN_BYTE;
			}
			for (auto* tr : UserWriteTRQueue[ch][c]) {
				total += (tr->dataAndMetadataSizeInByte + SECTOR_SIZE_IN_BYTE - 1) / SECTOR_SIZE_IN_BYTE;
			}
		}
	}
	return total;
}

bool TSUOutOfOrder::HasOutstandingTransactions() const
{
	if (!transaction_receive_slots.empty()) {
		return true;
	}
	for (unsigned int ch = 0; ch < channel_count; ch++) {
		for (unsigned int c = 0; c < chipsPerChannel; c++) {
			if (!UserReadTRQueue[ch][c].empty() || !UserWriteTRQueue[ch][c].empty() ||
				!GCReadTRQueue[ch][c].empty() || !GCWriteTRQueue[ch][c].empty() ||
				!GCEraseTRQueue[ch][c].empty() || !MappingReadTRQueue[ch][c].empty() ||
				!MappingWriteTRQueue[ch][c].empty()) {
				return true;
			}
		}
	}
	return false;
}

void TSUOutOfOrder::ExecuteSimulatorEvent(MQSimEngine::SimEvent *event)
{
	TSUBase::ExecuteSimulatorEvent(event);
}

void TSUOutOfOrder::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
	name_prefix = name_prefix + ".TSU";
	xmlwriter.WriteOpenTag(name_prefix);

	TSUBase::ReportResultsInXML(name_prefix, xmlwriter);

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			UserReadTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".User_Read_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			UserWriteTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".User_Write_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			MappingReadTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".Mapping_Read_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			MappingWriteTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".Mapping_Write_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			GCReadTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".GC_Read_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			GCWriteTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".GC_Write_TR_Queue", xmlwriter);
		}
	}

	for (unsigned int channelID = 0; channelID < channel_count; channelID++)
	{
		for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
		{
			GCEraseTRQueue[channelID][chip_cntr].ReportResultsInXML(name_prefix + ".GC_Erase_TR_Queue", xmlwriter);
		}
	}

	xmlwriter.WriteCloseTag();
}

void TSUOutOfOrder::Schedule()
{
	opened_scheduling_reqs--;
	if (opened_scheduling_reqs > 0)
	{
		return;
	}

	if (opened_scheduling_reqs < 0)
	{
		PRINT_ERROR("TSUOutOfOrder: Illegal status!");
	}

	if (transaction_receive_slots.size() == 0)
	{
		return;
	}

	for (std::list<NVMTransactionFlash *>::iterator it = transaction_receive_slots.begin(); it != transaction_receive_slots.end(); )
	{
		/* Skip transactions without valid address to avoid exception in issueCommandToChip */
		if ((*it)->address.ChannelID >= channel_count || (*it)->address.ChipID >= chipsPerChannel) {
			PRINT_ERROR("TSUOutOfOrder: Transaction has invalid address (Ch " << (unsigned)(*it)->address.ChannelID << " Chip " << (unsigned)(*it)->address.ChipID << "), skipping");
			++it;
			continue;
		}
		bool pushed = false;
		switch ((*it)->type)
		{
		case Transaction_Type::READ:
			switch ((*it)->source)
			{
			case Transaction_Source_Type::CACHE:
			case Transaction_Source_Type::USERIO:
				if (Max_Transactions_Per_Chip_Queue == 0 || UserReadTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].size() < Max_Transactions_Per_Chip_Queue) {
					UserReadTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
					pushed = true;
				}
				break;
			case Transaction_Source_Type::MAPPING:
				MappingReadTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
				pushed = true;
				break;
			case Transaction_Source_Type::GC_WL:
				GCReadTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
				pushed = true;
				break;
			default:
				PRINT_ERROR("TSUOutOfOrder: unknown source type for a read transaction!")
			}
			break;
		case Transaction_Type::WRITE:
			switch ((*it)->source)
			{
			case Transaction_Source_Type::CACHE:
			case Transaction_Source_Type::USERIO:
				if (Max_Transactions_Per_Chip_Queue == 0 || UserWriteTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].size() < Max_Transactions_Per_Chip_Queue) {
					UserWriteTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
					pushed = true;
				}
				break;
			case Transaction_Source_Type::MAPPING:
				MappingWriteTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
				pushed = true;
				break;
			case Transaction_Source_Type::GC_WL:
				GCWriteTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
				pushed = true;
				break;
			default:
				PRINT_ERROR("TSUOutOfOrder: unknown source type for a write transaction!")
			}
			break;
		case Transaction_Type::ERASE:
			GCEraseTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID].push_back((*it));
			pushed = true;
			break;
		default:
			break;
		}
		if (pushed)
			it = transaction_receive_slots.erase(it);
		else
			++it;
	}

	for (flash_channel_ID_type channelID = 0; channelID < channel_count; channelID++)
	{
		if (_NVMController->GetChannelStatus(channelID) == BusChannelStatus::IDLE)
		{
			for (unsigned int i = 0; i < chipsPerChannel; i++)
			{
				NVM::FlashMemory::FlashChip *chip = _NVMController->GetChip(channelID, Round_robin_turn_of_channel[channelID]);
				//The TSU does not check if the chip is idle or not since it is possible to suspend a busy chip and issue a new command
				processChipRequests(chip);
				Round_robin_turn_of_channel[channelID] = (flash_chip_ID_type)(Round_robin_turn_of_channel[channelID] + 1) % chipsPerChannel;
				if (_NVMController->GetChannelStatus(chip->ChannelID) != BusChannelStatus::IDLE)
				{
					break;
				}
			}
		}
	}
}

bool TSUOutOfOrder::serviceReadTransaction(NVM::FlashMemory::FlashChip *chip)
{
	Flash_Transaction_Queue *sourceQueue1 = nullptr, *sourceQueue2 = nullptr;

	//Flash transactions that are related to FTL mapping data have the highest priority
	if (MappingReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
	{
		sourceQueue1 = &MappingReadTRQueue[chip->ChannelID][chip->ChipID];
		if (ftl->GC_and_WL_Unit->GCIsInUrgentMode(chip) && GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue2 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
		}
		else if (UserReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue2 = &UserReadTRQueue[chip->ChannelID][chip->ChipID];
		}
	}
	else if (ftl->GC_and_WL_Unit->GCIsInUrgentMode(chip))
	{
		//If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
		if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
			if (UserReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			{
				sourceQueue2 = &UserReadTRQueue[chip->ChannelID][chip->ChipID];
			}
		}
		else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{	
			return false;
		}
		else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			return false;
		}
		else if (UserReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &UserReadTRQueue[chip->ChannelID][chip->ChipID];
		}
		else
		{
			return false;
		}
	}
	else
	{
		//If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
		if (UserReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &UserReadTRQueue[chip->ChannelID][chip->ChipID];
			if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			{
				sourceQueue2 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
			}
		}
		else if (UserWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			return false;
		}
		else if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
		}
		else
		{
			return false;
		}
	}

	bool suspensionRequired = false;
	ChipStatus cs = _NVMController->GetChipStatus(chip);
	switch (cs)
	{
	case ChipStatus::IDLE:
		break;
	case ChipStatus::WRITING:
		if (!programSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
		{
			return false;
		}
		if (_NVMController->ExpectedFinishTime(chip) - Simulator->Time() < writeReasonableSuspensionTimeForRead)
		{
			return false;
		}
		if (!_NVMController->IsDieSuspendable(chip, (*sourceQueue1->begin())->address.DieID)) {
			return false;
		}
		suspensionRequired = true;
		break;
	case ChipStatus::ERASING:
		if (!eraseSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
		{
			return false;
		}
		if (_NVMController->ExpectedFinishTime(chip) - Simulator->Time() < eraseReasonableSuspensionTimeForRead)
		{
			return false;
		}
		if (!_NVMController->IsDieSuspendable(chip, (*sourceQueue1->begin())->address.DieID)) {
			return false;
		}
		suspensionRequired = true;
		break;
	default:
		return false;
	}

	return issueCommandToChip(sourceQueue1, sourceQueue2, Transaction_Type::READ, suspensionRequired);
}

bool TSUOutOfOrder::serviceWriteTransaction(NVM::FlashMemory::FlashChip *chip)
{
	if (oneShotProgrammingEnabled && oneShotBundleSize > 1 && _NVMController->GetChipStatus(chip) == ChipStatus::IDLE)
		if (dispatchOneShotForChip(chip, nullptr, false))
			return true;

	Flash_Transaction_Queue *sourceQueue1 = nullptr, *sourceQueue2 = nullptr;

	//If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
	if (ftl->GC_and_WL_Unit->GCIsInUrgentMode(chip))
	{
		if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
			if (UserWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			{
				sourceQueue2 = &UserWriteTRQueue[chip->ChannelID][chip->ChipID];
			}
			else if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			{
				sourceQueue2 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
			}
		}
		else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			return false;
		}
		else if (UserWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		{
			sourceQueue1 = &UserWriteTRQueue[chip->ChannelID][chip->ChipID];
			if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			{
				sourceQueue2 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
			}
		}
		else if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0) {
			sourceQueue1 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
		}
		else
		{
			return false;
		}
	}
	//If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
	else if (UserWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
	{
		sourceQueue1 = &UserWriteTRQueue[chip->ChannelID][chip->ChipID];
		if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			sourceQueue2 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
		else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			sourceQueue2 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
	}
	else if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
	{
		sourceQueue1 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
		if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
			sourceQueue2 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
	}
	else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
		sourceQueue1 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
	else
		return false;

	bool suspensionRequired = false;
	ChipStatus cs = _NVMController->GetChipStatus(chip);
	switch (cs)
	{
	case ChipStatus::IDLE:
		break;
	case ChipStatus::ERASING:
		if (!eraseSuspensionEnabled || _NVMController->HasSuspendedCommand(chip))
			return false;
		if (_NVMController->ExpectedFinishTime(chip) - Simulator->Time() < eraseReasonableSuspensionTimeForWrite)
			return false;
		if (!_NVMController->IsDieSuspendable(chip, (*sourceQueue1->begin())->address.DieID)) {
			return false;
		}
		suspensionRequired = true;
		break;
	default:
		return false;
	}

	return issueCommandToChip(sourceQueue1, sourceQueue2, Transaction_Type::WRITE, suspensionRequired);
}

bool TSUOutOfOrder::serviceEraseTransaction(NVM::FlashMemory::FlashChip *chip)
{
	if (_NVMController->GetChipStatus(chip) != ChipStatus::IDLE)
	{
		return false;
	}

	Flash_Transaction_Queue *source_queue = &GCEraseTRQueue[chip->ChannelID][chip->ChipID];
	if (source_queue->size() == 0)
	{
		return false;
	}

	return issueCommandToChip(source_queue, nullptr, Transaction_Type::ERASE, false);
}
} // namespace SSD_Components
