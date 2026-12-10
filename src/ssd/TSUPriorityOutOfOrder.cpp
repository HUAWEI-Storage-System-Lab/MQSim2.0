#include "TSUPriorityOutOfOrder.h"
#include "Host_Interface_Defs.h"
#include "../nvm_chip/FlashMemory/FlashParameterSet.h"
#include "DeviceParameterSet.h"
#include "SSD_Defs.h"

namespace SSD_Components
{

TSUPriorityOutOfOrder::TSUPriorityOutOfOrder(const sim_object_id_type &id,
    FTL *ftl,
    NVMPHYONFINVDDR2 *NVMController,
    Flash_Technology_Type flashTechnology,
    unsigned int ChannelCount,
    unsigned int ChipNoPerChannel,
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
        Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER,
        flashTechnology,
        ChannelCount,
        ChipNoPerChannel,
        DieNoPerChip,
        PlaneNoPerDie,
        eraseSuspensionEnabled,
        programSuspensionEnabled,
        oneShotProgrammingEnabled,
        WriteReasonableSuspensionTimeForRead,
        EraseReasonableSuspensionTimeForRead,
        EraseReasonableSuspensionTimeForWrite)
{
    UserReadTRQueue = new Flash_Transaction_Queue **[channel_count];
    UserWriteTRQueue = new Flash_Transaction_Queue **[channel_count];
    GCReadTRQueue = new Flash_Transaction_Queue *[channel_count];
    GCWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
    GCEraseTRQueue = new Flash_Transaction_Queue *[channel_count];
    MappingReadTRQueue = new Flash_Transaction_Queue *[channel_count];
    MappingWriteTRQueue = new Flash_Transaction_Queue *[channel_count];
    nextPriorityClassRead = new IOFlowPriorityClass::Priority *[channel_count];
    nextPriorityClassWrite = new IOFlowPriorityClass::Priority * [channel_count];
    currentWeightRead = new int* [channel_count];
    currentWeightWrite = new int *[channel_count];
    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        UserReadTRQueue[channelID] = new Flash_Transaction_Queue *[chipsPerChannel];
        UserWriteTRQueue[channelID] = new Flash_Transaction_Queue *[chipsPerChannel];
        GCReadTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
        GCWriteTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
        GCEraseTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
        MappingReadTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
        MappingWriteTRQueue[channelID] = new Flash_Transaction_Queue[chipsPerChannel];
        nextPriorityClassRead[channelID] = new IOFlowPriorityClass::Priority[chipsPerChannel];
        nextPriorityClassWrite[channelID] = new IOFlowPriorityClass::Priority[chipsPerChannel];
        currentWeightRead[channelID] = new int[chipsPerChannel];
        currentWeightWrite[channelID] = new int[chipsPerChannel];
        for (unsigned int chipId = 0; chipId < chipsPerChannel; chipId++)
        {
            UserReadTRQueue[channelID][chipId] = new Flash_Transaction_Queue[IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS];
            UserWriteTRQueue[channelID][chipId] = new Flash_Transaction_Queue[IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS];
            nextPriorityClassRead[channelID][chipId] = IOFlowPriorityClass::URGENT;
            nextPriorityClassWrite[channelID][chipId] = IOFlowPriorityClass::URGENT;
            currentWeightRead[channelID][chipId] = IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH);
            currentWeightWrite[channelID][chipId] = IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH);
            for (unsigned int priorityClass = 0; priorityClass < IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {
                UserReadTRQueue[channelID][chipId][priorityClass].SetId("User_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId) + "@" + IOFlowPriorityClass::ToString(priorityClass));
                UserWriteTRQueue[channelID][chipId][priorityClass].SetId("User_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId) + "@" + IOFlowPriorityClass::ToString(priorityClass));
            }

            GCReadTRQueue[channelID][chipId].SetId("GC_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            MappingReadTRQueue[channelID][chipId].SetId("Mapping_Read_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            MappingWriteTRQueue[channelID][chipId].SetId("Mapping_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            GCWriteTRQueue[channelID][chipId].SetId("GC_Write_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
            GCEraseTRQueue[channelID][chipId].SetId("GC_Erase_TR_Queue@" + std::to_string(channelID) + "@" + std::to_string(chipId));
        }
    }
}

TSUPriorityOutOfOrder::~TSUPriorityOutOfOrder()
{
    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chipId = 0; chipId < chipsPerChannel; chipId++)
        {
            delete[] UserReadTRQueue[channelID][chipId];
            delete[] UserWriteTRQueue[channelID][chipId];
        }
        /* The per-channel pointer arrays allocated at
         * construction (`UserReadTRQueue[channelID] = new ...*[chipsPerChannel]`,
         * same for Write) were never released here -- only the innermost,
         * per-chip arrays were, inside the loop just above. Confirmed
         * single, exclusive ownership (every use of these two members is
         * local to this file); matches the exact per-channel release
         * pattern already used below for every other per-channel array. */
        delete[] UserReadTRQueue[channelID];
        delete[] UserWriteTRQueue[channelID];
        delete[] nextPriorityClassRead[channelID];
        delete[] nextPriorityClassWrite[channelID];
        delete[] currentWeightRead[channelID];
        delete[] currentWeightWrite[channelID];
        delete[] GCReadTRQueue[channelID];
        delete[] GCWriteTRQueue[channelID];
        delete[] GCEraseTRQueue[channelID];
        delete[] MappingReadTRQueue[channelID];
        delete[] MappingWriteTRQueue[channelID];
    }
    delete[] UserReadTRQueue;
    delete[] UserWriteTRQueue;
    delete[] nextPriorityClassRead;
    delete[] nextPriorityClassWrite;
    delete[] currentWeightRead;
    delete[] currentWeightWrite;
    delete[] GCReadTRQueue;
    delete[] GCWriteTRQueue;
    delete[] GCEraseTRQueue;
    delete[] MappingReadTRQueue;
    delete[] MappingWriteTRQueue;
}

void TSUPriorityOutOfOrder::StartSimulation()
{
}

void TSUPriorityOutOfOrder::ValidateSimulationConfig()
{
}

unsigned int TSUPriorityOutOfOrder::GetTotalUserQueueDepthInSectors() const
{
	unsigned int total = 0;
	for (unsigned int ch = 0; ch < channel_count; ch++) {
		for (unsigned int c = 0; c < chipsPerChannel; c++) {
			for (unsigned int p = 0; p < IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS; p++) {
				for (auto* tr : UserReadTRQueue[ch][c][p]) {
					total += (tr->dataAndMetadataSizeInByte + SECTOR_SIZE_IN_BYTE - 1) / SECTOR_SIZE_IN_BYTE;
				}
				for (auto* tr : UserWriteTRQueue[ch][c][p]) {
					total += (tr->dataAndMetadataSizeInByte + SECTOR_SIZE_IN_BYTE - 1) / SECTOR_SIZE_IN_BYTE;
				}
			}
		}
	}
	return total;
}

bool TSUPriorityOutOfOrder::HasOutstandingTransactions() const
{
	if (!transaction_receive_slots.empty()) {
		return true;
	}
	for (unsigned int ch = 0; ch < channel_count; ch++) {
		for (unsigned int c = 0; c < chipsPerChannel; c++) {
			if (!GCReadTRQueue[ch][c].empty() || !GCWriteTRQueue[ch][c].empty() ||
				!GCEraseTRQueue[ch][c].empty() || !MappingReadTRQueue[ch][c].empty() ||
				!MappingWriteTRQueue[ch][c].empty()) {
				return true;
			}
			for (unsigned int p = 0; p < IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS; p++) {
				if (!UserReadTRQueue[ch][c][p].empty() || !UserWriteTRQueue[ch][c][p].empty()) {
					return true;
				}
			}
		}
	}
	return false;
}

void TSUPriorityOutOfOrder::ExecuteSimulatorEvent(MQSimEngine::SimEvent *event)
{
    TSUBase::ExecuteSimulatorEvent(event);
}

void TSUPriorityOutOfOrder::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter)
{
    name_prefix = name_prefix + ".TSU";
    xmlwriter.WriteOpenTag(name_prefix);

    TSUBase::ReportResultsInXML(name_prefix, xmlwriter);

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
        {
            for (unsigned int priorityClass = 0; priorityClass < IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {
                UserReadTRQueue[channelID][chip_cntr][priorityClass].ReportResultsInXML(name_prefix + ".User_Read_TR_Queue.Priority." + IOFlowPriorityClass::ToString(priorityClass), xmlwriter);
            }
        }
    }

    for (unsigned int channelID = 0; channelID < channel_count; channelID++)
    {
        for (unsigned int chip_cntr = 0; chip_cntr < chipsPerChannel; chip_cntr++)
        {
            for (unsigned int priorityClass = 0; priorityClass < IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS; priorityClass++)
            {
                UserWriteTRQueue[channelID][chip_cntr][priorityClass].ReportResultsInXML(name_prefix + ".User_Write_TR_Queue.Priority." + IOFlowPriorityClass::ToString(priorityClass), xmlwriter);
            }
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

void TSUPriorityOutOfOrder::Schedule()
{
    opened_scheduling_reqs--;
    if (opened_scheduling_reqs > 0)
    {
        return;
    }

    if (opened_scheduling_reqs < 0)
    {
        PRINT_ERROR("TSUPriorityOutOfOrder: Illegal status!");
    }

    if (transaction_receive_slots.size() == 0)
    {
        return;
    }

    for (std::list<NVMTransactionFlash *>::iterator it = transaction_receive_slots.begin();
         it != transaction_receive_slots.end(); )
    {
        if ((*it)->address.ChannelID >= channel_count || (*it)->address.ChipID >= chipsPerChannel) {
            PRINT_ERROR("TSUPriorityOutOfOrder: transaction has invalid address (ChannelID=" << (*it)->address.ChannelID << ", ChipID=" << (*it)->address.ChipID << "), skipping");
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
                {
                    IOFlowPriorityClass::Priority p = ((*it)->priorityClass != IOFlowPriorityClass::UNDEFINED)
                        ? (*it)->priorityClass : IOFlowPriorityClass::HIGH;
                    auto& q = UserReadTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID][static_cast<int>(p)];
                    if (Max_Transactions_Per_Chip_Queue == 0 || q.size() < Max_Transactions_Per_Chip_Queue) {
                        q.push_back((*it));
                        pushed = true;
                    }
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
                PRINT_ERROR("TSUPriorityOutOfOrder: unknown source type for a read transaction!")
            }
            break;
        case Transaction_Type::WRITE:
            switch ((*it)->source)
            {
            case Transaction_Source_Type::CACHE:
            case Transaction_Source_Type::USERIO:
                {
                    IOFlowPriorityClass::Priority p = ((*it)->priorityClass != IOFlowPriorityClass::UNDEFINED)
                        ? (*it)->priorityClass : IOFlowPriorityClass::HIGH;
                    auto& q = UserWriteTRQueue[(*it)->address.ChannelID][(*it)->address.ChipID][static_cast<int>(p)];
                    if (Max_Transactions_Per_Chip_Queue == 0 || q.size() < Max_Transactions_Per_Chip_Queue) {
                        q.push_back((*it));
                        pushed = true;
                    }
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
                PRINT_ERROR("TSUPriorityOutOfOrder: unknown source type for a write transaction!")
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
                if (!serviceReadTransaction(chip))
                {
                    if (!serviceWriteTransaction(chip))
                    {
                        serviceEraseTransaction(chip);
                    }
                }
                Round_robin_turn_of_channel[channelID] = (flash_chip_ID_type)(Round_robin_turn_of_channel[channelID] + 1) % chipsPerChannel;
                if (_NVMController->GetChannelStatus(chip->ChannelID) != BusChannelStatus::IDLE)
                {
                    break;
                }
            }
        }
    }
}

Flash_Transaction_Queue *TSUPriorityOutOfOrder::getNextReadServiceQueue(NVM::FlashMemory::FlashChip *chip)
{
    if (UserReadTRQueue[chip->ChannelID][chip->ChipID][IOFlowPriorityClass::URGENT].size() > 0)
    {
        return &UserReadTRQueue[chip->ChannelID][chip->ChipID][IOFlowPriorityClass::URGENT];
    }

    int numberOfTries = 0;
    while(numberOfTries < IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH))
    {
        nextPriorityClassRead[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::ToPriority((nextPriorityClassRead[chip->ChannelID][chip->ChipID] + 1) % IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS);
        if (nextPriorityClassRead[chip->ChannelID][chip->ChipID] == IOFlowPriorityClass::URGENT)
        {
            nextPriorityClassRead[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::HIGH;
        }
        if (nextPriorityClassRead[chip->ChannelID][chip->ChipID] == IOFlowPriorityClass::HIGH)
        {
            numberOfTries++;
            currentWeightRead[chip->ChannelID][chip->ChipID]--;
            if (currentWeightRead[chip->ChannelID][chip->ChipID] <= 0)
            {
                currentWeightRead[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH);
            }
        }
        if (IOFlowPriorityClass::GetSchedulingWeight(nextPriorityClassRead[chip->ChannelID][chip->ChipID]) >= currentWeightRead[chip->ChannelID][chip->ChipID]
            && UserReadTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassRead[chip->ChannelID][chip->ChipID]].size() > 0)
        {
            return &UserReadTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassRead[chip->ChannelID][chip->ChipID]];
        }
    }

    // The weighted scan can finish just before reaching a non-empty lower-priority
    // queue. Fall back to any available queue so outstanding I/O cannot deadlock.
    for (int priority = IOFlowPriorityClass::HIGH; priority <= IOFlowPriorityClass::LOW; priority++)
    {
        if (!UserReadTRQueue[chip->ChannelID][chip->ChipID][priority].empty())
            return &UserReadTRQueue[chip->ChannelID][chip->ChipID][priority];
    }

    return nullptr;
}

bool TSUPriorityOutOfOrder::serviceReadTransaction(NVM::FlashMemory::FlashChip *chip)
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
        else
        {
            sourceQueue2 = getNextReadServiceQueue(chip);
        }
    }
    else if (ftl->GC_and_WL_Unit->GCIsInUrgentMode(chip))
    {
        //If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
        if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
            sourceQueue2 = getNextReadServiceQueue(chip);
        }
        else if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else
        {
            sourceQueue1 = getNextReadServiceQueue(chip);
            if (sourceQueue1 == nullptr)
            {
                return false;
            }
        }
    }
    else
    {
        //If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
        sourceQueue1 = getNextReadServiceQueue(chip);
        if (sourceQueue1 != nullptr)
        {
            if (GCReadTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
            {
                sourceQueue2 = &GCReadTRQueue[chip->ChannelID][chip->ChipID];
            }
        }
        else if (getNextWriteServiceQueue(chip) != nullptr)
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

Flash_Transaction_Queue *TSUPriorityOutOfOrder::getNextWriteServiceQueue(NVM::FlashMemory::FlashChip *chip)
{
    if (UserWriteTRQueue[chip->ChannelID][chip->ChipID][IOFlowPriorityClass::URGENT].size() > 0)
    {
        return &UserWriteTRQueue[chip->ChannelID][chip->ChipID][IOFlowPriorityClass::URGENT];
    }

    int numberOfTries = 0;
    while (numberOfTries < IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH))
    {
        nextPriorityClassWrite[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::ToPriority((nextPriorityClassWrite[chip->ChannelID][chip->ChipID] + 1) % IOFlowPriorityClass::NUMBER_OF_PRIORITY_LEVELS);
        if (nextPriorityClassWrite[chip->ChannelID][chip->ChipID] == IOFlowPriorityClass::URGENT)
        {
            nextPriorityClassWrite[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::HIGH;
        }
        if (nextPriorityClassWrite[chip->ChannelID][chip->ChipID] == IOFlowPriorityClass::HIGH)
        {
            numberOfTries++;
            currentWeightWrite[chip->ChannelID][chip->ChipID]--;
            if (currentWeightWrite[chip->ChannelID][chip->ChipID] <= 0)
            {
                currentWeightWrite[chip->ChannelID][chip->ChipID] = IOFlowPriorityClass::GetSchedulingWeight(IOFlowPriorityClass::HIGH);
            }
        }
        if (IOFlowPriorityClass::GetSchedulingWeight(nextPriorityClassWrite[chip->ChannelID][chip->ChipID]) >= currentWeightWrite[chip->ChannelID][chip->ChipID]
            && UserWriteTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassWrite[chip->ChannelID][chip->ChipID]].size() > 0)
        {
            return &UserWriteTRQueue[chip->ChannelID][chip->ChipID][nextPriorityClassWrite[chip->ChannelID][chip->ChipID]];
        }
    }

    for (int priority = IOFlowPriorityClass::HIGH; priority <= IOFlowPriorityClass::LOW; priority++)
    {
        if (!UserWriteTRQueue[chip->ChannelID][chip->ChipID][priority].empty())
            return &UserWriteTRQueue[chip->ChannelID][chip->ChipID][priority];
    }

    return nullptr;
}

bool TSUPriorityOutOfOrder::serviceWriteTransaction(NVM::FlashMemory::FlashChip *chip)
{
    if (oneShotProgrammingEnabled && oneShotBundleSize > 1 && _NVMController->GetChipStatus(chip) == ChipStatus::IDLE)
        if (dispatchOneShotForChip(chip, nullptr, false))
            return true;

    Flash_Transaction_Queue* sourceQueue1 = nullptr, * sourceQueue2 = nullptr;
    //If flash transactions related to GC are prioritzed (non-preemptive execution mode of GC), then GC queues are checked first
    if (ftl->GC_and_WL_Unit->GCIsInUrgentMode(chip))
    {
        if (GCWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            sourceQueue1 = &GCWriteTRQueue[chip->ChannelID][chip->ChipID];
            sourceQueue2 = getNextWriteServiceQueue(chip);
            if (sourceQueue2 == NULL) {
                if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
                    sourceQueue2 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
            }
        }
        else if (GCEraseTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
        {
            return false;
        }
        else
        {
            sourceQueue1 = getNextWriteServiceQueue(chip);
            if (sourceQueue1 != NULL)
            {
                if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
                    sourceQueue2 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
            }
            else
            {
                if (MappingWriteTRQueue[chip->ChannelID][chip->ChipID].size() > 0)
                    sourceQueue1 = &MappingWriteTRQueue[chip->ChannelID][chip->ChipID];
                else
                    return false;
            }
        }
    }
    else
    {
        //If GC is currently executed in the preemptive mode, then user IO transaction queues are checked first
        sourceQueue1 = getNextWriteServiceQueue(chip);
        if (sourceQueue1 != NULL)
        {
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
    }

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

bool TSUPriorityOutOfOrder::serviceEraseTransaction(NVM::FlashMemory::FlashChip *chip)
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
