#include <algorithm>
#include <stdexcept>
#include "../sim/Engine.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"

namespace SSD_Components {
	/*hack: using this style to emulate event/delegate*/

	NVMPHYONFINVDDR2::NVMPHYONFINVDDR2(const sim_object_id_type& id, ONFIChannelBase** channels,
		unsigned int ChannelCount, unsigned int chipsPerChannel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie,
		DeviceStats& device_stats)
		: NVMPHYONFI(id, ChannelCount, chipsPerChannel, DieNoPerChip, PlaneNoPerDie),
		  device_stats_(device_stats), channels(channels)
	{
		WaitingReadTX = new Flash_Transaction_Queue[channel_count];
		WaitingGCRead_TX = new Flash_Transaction_Queue[channel_count];
		WaitingMappingRead_TX = new Flash_Transaction_Queue[channel_count];
		WaitingCopybackWrites = new std::list<DieBookKeepingEntry*>[channel_count];
		WaitingDataInSCA = new std::list<DieBookKeepingEntry*>[channel_count];
		WaitingColumnChangeSCA = new std::list<NVMTransactionFlash*>[channel_count];
		WaitingProgramConfirmSCA = new std::list<DieBookKeepingEntry*>[channel_count];
		WaitingSCESCA = new std::list<DieBookKeepingEntry*>[channel_count];
		WaitingSCTSCA = new std::list<DieBookKeepingEntry*>[channel_count];
		bookKeepingTable = new ChipBookKeepingEntry*[channel_count];
		for (unsigned int channelID = 0; channelID < channel_count; channelID++) {
			bookKeepingTable[channelID] = new ChipBookKeepingEntry[chipsPerChannel];
			for (unsigned int chipID = 0; chipID < chipsPerChannel; chipID++) {
				bookKeepingTable[channelID][chipID].Expected_command_exec_finish_time = T0; 
				bookKeepingTable[channelID][chipID].Last_transfer_finish_time = T0;
				bookKeepingTable[channelID][chipID].Die_book_keeping_records = new DieBookKeepingEntry[DieNoPerChip];
				bookKeepingTable[channelID][chipID].Status = ChipStatus::IDLE;
				bookKeepingTable[channelID][chipID].HasSuspend = false;
				bookKeepingTable[channelID][chipID].WaitingReadTXCount = 0;
				bookKeepingTable[channelID][chipID].No_of_active_dies = 0;
				for (unsigned int dieID = 0; dieID < DieNoPerChip; dieID++) {
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ActiveCommand = nullptr;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ActiveTransactions.clear();
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].SuspendedCommand = nullptr;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].SuspendedTransactions.clear();
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Free = true;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Suspended = false;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].DieInterleavedTime = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].Expected_finish_time = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].RemainingExecTime = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].ProgramCAPhaseEndTime = INVALID_TIME;
					bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID].SceCompletionTime = INVALID_TIME;
				}
			}
		}
	}

	NVMPHYONFINVDDR2::~NVMPHYONFINVDDR2() {
		for (unsigned int channelID = 0; channelID < channel_count; channelID++) {
			for (unsigned int chipID = 0; chipID < chipsPerChannel; chipID++) {
				for (unsigned int dieID = 0; dieID < die_no_per_chip; dieID++) {
					DieBookKeepingEntry& die = bookKeepingTable[channelID][chipID].Die_book_keeping_records[dieID];
					delete die.ActiveCommand;
					if (die.SuspendedCommand != die.ActiveCommand) {
						delete die.SuspendedCommand;
					}
				}
				delete[] bookKeepingTable[channelID][chipID].Die_book_keeping_records;
			}
			delete[] bookKeepingTable[channelID];
			// Entries point into Die_book_keeping_records and are not separately allocated.
			WaitingCopybackWrites[channelID].clear();
			WaitingDataInSCA[channelID].clear();
			WaitingColumnChangeSCA[channelID].clear();
			WaitingProgramConfirmSCA[channelID].clear();
			WaitingSCESCA[channelID].clear();
			WaitingSCTSCA[channelID].clear();
		}
		delete[] bookKeepingTable;
		delete[] WaitingReadTX;
		delete[] WaitingGCRead_TX;
		delete[] WaitingMappingRead_TX;
		delete[] WaitingCopybackWrites;
		delete[] WaitingDataInSCA;
		delete[] WaitingColumnChangeSCA;
		delete[] WaitingProgramConfirmSCA;
		delete[] WaitingSCESCA;
		delete[] WaitingSCTSCA;
		// The builder allocates the channel pointer table with new[]. Channel
		// objects themselves are owned and destroyed by SSDDevice.
		delete[] channels;
	}

	void NVMPHYONFINVDDR2::SetupTriggers()
	{
		SimObject::SetupTriggers();
		for (unsigned int i = 0; i < channel_count; i++) {
			for (unsigned int j = 0; j < chipsPerChannel; j++) {
				channels[i]->Chips[j]->ConnectToChipReadySignal(handleReadySignalFromChip, this);
			}
		}
	}

	void NVMPHYONFINVDDR2::ValidateSimulationConfig()
	{
	}

	void NVMPHYONFINVDDR2::StartSimulation()
	{
	}

	inline BusChannelStatus NVMPHYONFINVDDR2::GetChannelStatus(flash_channel_ID_type channelID)
	{
		/* M1.3.  For an SCA channel, "the channel is busy" -- the condition
		 * that gates whether TSU may dispatch a NEW command -- means the CA
		 * bus specifically, not the DQ bus: a different LUN's DQ burst may
		 * still be ACTIVE or PAUSED while a new command's CA phase proceeds
		 * (the entire point of SCA). Mapping onto the existing
		 * BusChannelStatus return type means every existing caller --
		 * TSUBase::handleChannelIdleSignal/handleChipIdleSignal and anywhere
		 * else GetChannelStatus()==BUSY gates dispatch -- needs NO changes
		 * at all for SCA to work correctly through them. */
		ONFIChannelBase* ch = channels[channelID];
		if (ch->ScaArbiter != nullptr) {
			return (ch->ScaArbiter->GetCABusStatus() == SCACABusStatus::BUSY)
				? BusChannelStatus::BUSY : BusChannelStatus::IDLE;
		}
		return ch->GetStatus();
	}

	inline NVM::FlashMemory::FlashChip* NVMPHYONFINVDDR2::GetChip(flash_channel_ID_type channelID, flash_chip_ID_type chipID)
	{
		return channels[channelID]->Chips[chipID];
	}

	LPA_type NVMPHYONFINVDDR2::GetMetadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
	{
		return channels[channe_id]->Chips[chip_id]->GetMetadata(die_id, plane_id, block_id, page_id);
	}

	inline bool NVMPHYONFINVDDR2::HasSuspendedCommand(NVM::FlashMemory::FlashChip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].HasSuspend;
	}

	inline ChipStatus NVMPHYONFINVDDR2::GetChipStatus(NVM::FlashMemory::FlashChip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].Status;
	}
	
	inline bool NVMPHYONFINVDDR2::IsDieAvailable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID)
	{
		// Exactly the condition SendCommandToChip tests before it will accept a
		// command that does not carry suspendRequired.  Kept as one expression so
		// the two cannot drift apart.
		return bookKeepingTable[chip->ChannelID][chip->ChipID].Die_book_keeping_records[dieID].Free;
	}

	inline bool NVMPHYONFINVDDR2::IsDieSuspendable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID)
	{ return chip->IsDieSuspendable(dieID); }

	inline sim_time_type NVMPHYONFINVDDR2::ExpectedFinishTime(NVM::FlashMemory::FlashChip* chip)
	{
		return bookKeepingTable[chip->ChannelID][chip->ChipID].Expected_command_exec_finish_time;
	}

	sim_time_type NVMPHYONFINVDDR2::ExpectedFinishTime(NVMTransactionFlash* transaction)
	{
		return ExpectedFinishTime(channels[transaction->address.ChannelID]->Chips[transaction->address.ChipID]);
	}


	sim_time_type NVMPHYONFINVDDR2::ExpectedTransferTime(NVMTransactionFlash* transaction)
	{
		return channels[transaction->address.ChannelID]->DataInTransferTime(transaction->dataAndMetadataSizeInByte);
	}

	NVMTransactionFlash* NVMPHYONFINVDDR2::IsChipBusyWithStream(NVMTransactionFlash* transaction)
	{
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction->address.ChannelID][transaction->address.ChipID];
		stream_id_type stream_id = transaction->Stream_id;

		for (unsigned int die_id = 0; die_id < die_no_per_chip; die_id++) {
			for (auto &tr : chipBKE->Die_book_keeping_records[die_id].ActiveTransactions) {
				if (tr->Stream_id == stream_id) {
					return tr;
				}
			}
		}

		return nullptr;
	}

	bool NVMPHYONFINVDDR2::IsChipBusy(NVMTransactionFlash* transaction)
	{
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction->address.ChannelID][transaction->address.ChipID];
		return (chipBKE->Status != ChipStatus::IDLE);
	}

	void NVMPHYONFINVDDR2::ChangeFlashPageStatusForPreconditioning(const NVM::FlashMemory::PhysicalPageAddress& page_address, const LPA_type lpa)
	{
		channels[page_address.ChannelID]->Chips[page_address.ChipID]->ChangeMemoryStatusPreconditioning(&page_address, &lpa);
	}
	
	void NVMPHYONFINVDDR2::SendCommandToChip(std::list<NVMTransactionFlash*>& transaction_list)
	{
		/* DEFENCE IN DEPTH, not the repair for N-35.  That was a TSU ownership
		 * defect -- a nested dispatch clearing the outer invocation's list -- and it
		 * is fixed in TSUBase by giving each invocation its own list.
		 *
		 * This precondition exists because front() on an empty std::list is
		 * undefined: it returned the sentinel, which read as null, and the member
		 * access below faulted at offset 0x3c rather than reporting anything. A
		 * command with no transactions is meaningless at this layer, so it is
		 * refused rather than diagnosed sixty bytes into a null page.
		 *
		 * After the TSU repair this must never fire in valid execution; if it does,
		 * a caller has broken the dispatch contract and that is a defect. */
		if (transaction_list.empty()) {
			PRINT_ERROR("A flash command was issued with no transactions in it. The dispatch "
				"contract requires a non-empty transaction list; an empty one means the caller's "
				"command state was lost or overwritten before it reached the PHY.")
		}
		ONFIChannelBase* target_channel = channels[transaction_list.front()->address.ChannelID];

		/* M1.3.  SCA channels dispatch through their own path -- a genuinely
		 * different resource-acquisition pattern (separate CA/DQ buses), not
		 * a faster Conventional channel -- then return. Every line below
		 * this check is the Conventional path, completely unchanged. */
		if (target_channel->ScaArbiter != nullptr) {
			sendCommandToChipSCA(transaction_list);
			return;
		}

		NVM::FlashMemory::FlashChip* targetChip = target_channel->Chips[transaction_list.front()->address.ChipID];
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction_list.front()->address.ChannelID][transaction_list.front()->address.ChipID];
		DieBookKeepingEntry* dieBKE = &chipBKE->Die_book_keeping_records[transaction_list.front()->address.DieID];

		/*If this is not a die-interleaved command execution, and the channel is already busy,
		* then something illegarl is happening*/
		if (target_channel->GetStatus() == BusChannelStatus::BUSY && chipBKE->OngoingDieCMDTransfers.size() == 0) {
			PRINT_ERROR("Bus " << target_channel->ChannelID << ": starting communication on a busy flash channel!");
		}

		sim_time_type suspendTime = 0;
		if (!dieBKE->Free) {
			if (transaction_list.front()->suspendRequired) {
				switch (dieBKE->ActiveTransactions.front()->type) {
					case Transaction_Type::WRITE:
						device_stats_.IssuedSuspendProgramCMD++;
						suspendTime = target_channel->Timing.ProgramSuspendCommandTime + targetChip->GetSuspendProgramTime();
						break;
					case Transaction_Type::ERASE:
						device_stats_.IssuedSuspendEraseCMD++;
						suspendTime = target_channel->Timing.EraseSuspendCommandTime + targetChip->GetSuspendEraseTime();
						break;
					default:
						PRINT_ERROR("Read suspension is not supported!")
				}
				targetChip->Suspend(transaction_list.front()->address.DieID);
				dieBKE->PrepareSuspend();
				chipBKE->PrepareSuspend();
			} else {
				// Not a suspension request at all: a command was issued to a die
				// that is already executing one.  The old message here said "Read
				// suspension is not supported!", copied from the case above, and
				// sent every reader of this failure looking for a read-suspension
				// problem that was not there -- N-45 was diagnosed twice against
				// the wrong mechanism because of it.  The caller's precondition is
				// what failed; say so.
				PRINT_ERROR("Channel " << transaction_list.front()->address.ChannelID
					<< ", chip " << transaction_list.front()->address.ChipID
					<< ", die " << transaction_list.front()->address.DieID
					<< ": a " << (transaction_list.front()->type == Transaction_Type::READ ? "read"
						: transaction_list.front()->type == Transaction_Type::WRITE ? "write" : "erase")
					<< " command was issued to a die that is already busy, and the command"
					" does not request suspension. The scheduler must re-check that the die"
					" is available immediately before issuing.")
			}
		}

		dieBKE->Free = false;
		dieBKE->ActiveCommand = new NVM::FlashMemory::Flash_Command();
		for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
			it != transaction_list.end(); it++) {
			dieBKE->ActiveTransactions.push_back(*it);
			dieBKE->ActiveCommand->Address.push_back((*it)->address);
			dieBKE->ActiveCommand->Mode = (*it)->Mode;
			NVM::FlashMemory::PageMetadata metadata;
			metadata.LPA = (*it)->LPA;
			dieBKE->ActiveCommand->Meta_data.push_back(metadata);
		}

		switch (transaction_list.front()->type) {
			case Transaction_Type::READ:
                for (NVMTransactionFlash* tx : transaction_list) {
                    switch(tx->source)
                    {
                        case Transaction_Source_Type::USERIO:
                            device_stats_.IssuedUserIOReadTransaction++;
                            break;
                        case Transaction_Source_Type::CACHE:
                            device_stats_.IssuedUserIOReadTransaction++;
                            break;
                        case Transaction_Source_Type::GC_WL:
                            device_stats_.IssuedGCReadTransaction++;
                            break;
                        case Transaction_Source_Type::MAPPING:
                            device_stats_.IssuedMappingReadTransaction++;
                            break;
                    }
                }

				if (transaction_list.size() == 1) {
					device_stats_.IssuedSingleReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE;
					DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending read command to chip for LPA: " << transaction_list.front()->LPA)
				} else {
					device_stats_.IssuedMultiplaneReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_MULTIPLANE;
					DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending multi-plane read command to chip for LPA: " << transaction_list.front()->LPA)
				}

				for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->statTransferTime += target_channel->Timing.ReadCommandTime[transaction_list.size()];
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
					Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()], this,
						dieBKE, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
					chipBKE->Last_transfer_finish_time += suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);

				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			case Transaction_Type::WRITE:
                for (NVMTransactionFlash* tx : transaction_list) {
                    switch(tx->source)
                    {
                        case Transaction_Source_Type::USERIO:
                            device_stats_.IssuedUserIOProgramTransaction++;
                            break;
                        case Transaction_Source_Type::CACHE:
                            device_stats_.IssuedUserIOProgramTransaction++;
                            break;
                        case Transaction_Source_Type::GC_WL:
                            device_stats_.IssuedGCProgramTransaction++;
                            break;
                        case Transaction_Source_Type::MAPPING:
                            device_stats_.IssuedMappingProgramTransaction++;
                            break;
                    }
                }

				if (((NVMTransactionFlashWR*)transaction_list.front())->ExecutionMode == WriteExecutionModeType::SIMPLE) {
					int cmd_time_index = static_cast<int>(transaction_list.size());
					bool isOneShotProgram = ((NVMTransactionFlashWR*)transaction_list.front())->IsOneShotProgram;

					if (isOneShotProgram) {
						int involvedPlanes = 0;
						/* See FlashChip.cpp's own identical fix comment --
						 * same sentinel-via-signed/unsigned-mismatch pattern,
						 * same explicit "seen yet" flag fix. */
						bool haveLastPlaneId = false;
						flash_plane_ID_type lastPlaneId = 0;
						for (auto tr : transaction_list)
						{
							if (!haveLastPlaneId || tr->address.PlaneID != lastPlaneId)
							{
								lastPlaneId = tr->address.PlaneID;
								haveLastPlaneId = true;
								involvedPlanes++;
							}
						}
						cmd_time_index = involvedPlanes;
						/* Q-12: one increment per issued command, beside the command code it
						 * belongs to, which is where the two ordinary arms below count theirs.
						 * The transaction loop above has already counted the transactions this
						 * command carries; these two count the COMMAND, once. */
						if(involvedPlanes == 1) {
							device_stats_.IssuedSinglePlaneOneShotProgramCMD++;
							dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_ONE_SHOT;
						} else {
							device_stats_.IssuedMultiplaneOneShotProgramCMD++;
							dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE;
						}
						DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending one-shot program command to chip for LPA: " << transaction_list.front()->LPA)
					} else if (transaction_list.size() == 1) {
						device_stats_.IssuedSingleProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE;
						DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending program command to chip for LPA: " << transaction_list.front()->LPA)
					} else {
						device_stats_.IssuedMultiplaneProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_MULTIPLANE;
						DEBUG("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending multi-plane program command to chip for LPA: " << transaction_list.front()->LPA)
					}

					sim_time_type data_transfer_time = 0;

					for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->statTransferTime += target_channel->Timing.ProgramCommandTime[cmd_time_index] + target_channel->DataInTransferTime((*it)->dataAndMetadataSizeInByte);
						data_transfer_time += target_channel->DataInTransferTime((*it)->dataAndMetadataSizeInByte);
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDDataInXfer();
						chipBKE->Status = ChipStatus::CMD_DATA_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->Timing.ProgramCommandTime[cmd_time_index] + data_transfer_time;
						Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + target_channel->Timing.ProgramCommandTime[cmd_time_index] + data_transfer_time,
							this, dieBKE, (int)NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + target_channel->Timing.ProgramCommandTime[cmd_time_index] + data_transfer_time;
						chipBKE->Last_transfer_finish_time += suspendTime + target_channel->Timing.ProgramCommandTime[cmd_time_index] + data_transfer_time;
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);

					dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
					if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
						chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
					}
				} else {
					//Copyback write for GC

					if (transaction_list.size() == 1) {
						device_stats_.IssuedCopybackReadCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK;
					} else {
						device_stats_.IssuedMultiplaneCopybackProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK_MULTIPLANE;
					}

					for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->statTransferTime += target_channel->Timing.ReadCommandTime[transaction_list.size()];
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDXfer();
						chipBKE->Status = ChipStatus::CMD_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
						Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()], this,
							dieBKE, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
						chipBKE->Last_transfer_finish_time += suspendTime + target_channel->Timing.ReadCommandTime[transaction_list.size()];
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);

					dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
					if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
						chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
					}
				}
				break;
			case Transaction_Type::ERASE:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << transaction_list.front()->address.DieID << ": Sending erase command to chip")
				if (transaction_list.size() == 1) {
					device_stats_.IssuedEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK;
				} else {
					device_stats_.IssuedMultiplaneEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK_MULTIPLANE;
				}

				for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->statTransferTime += target_channel->Timing.EraseCommandTime[transaction_list.size()];
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + target_channel->Timing.EraseCommandTime[transaction_list.size()];
					Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + target_channel->Timing.EraseCommandTime[transaction_list.size()],
						this, dieBKE, (int)NVDDR2_SimEventType::ERASE_SETUP_COMPLETED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + target_channel->Timing.EraseCommandTime[transaction_list.size()];
					chipBKE->Last_transfer_finish_time += suspendTime + target_channel->Timing.EraseCommandTime[transaction_list.size()];
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);

				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			default:
				throw std::invalid_argument("NVMPHYONFINVDDR2: Unhandled event specified!");
		}

		target_channel->SetStatus(BusChannelStatus::BUSY, targetChip);
	}

	void NVMPHYONFINVDDR2::ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, const void* status_info)
	{
		channels[((NVM::FlashMemory::PhysicalPageAddress*)address)->ChannelID]->Chips[((NVM::FlashMemory::PhysicalPageAddress*)address)->ChipID]->ChangeMemoryStatusPreconditioning(address, status_info);
	}
	void NVMPHYONFINVDDR2::ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, void* status_info)
	{
		channels[((NVM::FlashMemory::PhysicalPageAddress*)address)->ChannelID]->Chips[((NVM::FlashMemory::PhysicalPageAddress*)address)->ChipID]->ReadMemoryStatusPreconditioning(address, status_info);
	}


	void copy_read_data_to_transaction(NVMTransactionFlashRD* read_transaction, NVM::FlashMemory::Flash_Command* command)
	{
		int i = 0;
		for (auto &address : command->Address) {
			// check if we are not reading a page that has not been written before
			if (address.PlaneID == read_transaction->address.PlaneID &&
				   command->Meta_data[i].LPA != NO_LPA) {
				read_transaction->LPA = command->Meta_data[i].LPA;
			}
			i++;
		}
	}

	void NVMPHYONFINVDDR2::ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev)
	{
		DieBookKeepingEntry* dieBKE = (DieBookKeepingEntry*)ev->Parameters;
		flash_channel_ID_type channel_id = dieBKE->ActiveTransactions.front()->address.ChannelID;
		ONFIChannelBase* targetChannel = channels[channel_id];
		NVM::FlashMemory::FlashChip* targetChip = targetChannel->Chips[dieBKE->ActiveTransactions.front()->address.ChipID];
		ChipBookKeepingEntry *chipBKE = &bookKeepingTable[channel_id][targetChip->ChipID];

		/* M1.3.  Decided by the event's OWN channel, not by ev->Type, so
		 * there is no risk of misinterpreting an SCA_SimEventType value as
		 * an NVDDR2_SimEventType one or vice versa (both enums number from
		 * 0). Every line below this check, for a Conventional channel's
		 * event, is unchanged. */
		if (targetChannel->ScaArbiter != nullptr) {
			executeSimulatorEventSCA(ev);
			return;
		}

		switch ((NVDDR2_SimEventType)ev->Type) {
			case NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->address.DieID << ": READ_CMD_ADDR_TRANSFERRED ")
				targetChip->EndCMDXfer(dieBKE->ActiveCommand);
				for (auto tr : dieBKE->ActiveTransactions) {
					tr->statExecutionTime = dieBKE->Expected_finish_time - Simulator->Time();
				}
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					performInterleavedCmdDataTransfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::READING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::ERASE_SETUP_COMPLETED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->address.DieID << ": ERASE_SETUP_COMPLETED ")
				targetChip->EndCMDXfer(dieBKE->ActiveCommand);
				for (auto &tr : dieBKE->ActiveTransactions) {
					tr->statExecutionTime = dieBKE->Expected_finish_time - Simulator->Time();
				}
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					performInterleavedCmdDataTransfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::ERASING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED:
			case NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->address.DieID <<  ": PROGRAM_CMD_ADDR_DATA_TRANSFERRED " )
				targetChip->EndCMDDataInXfer(dieBKE->ActiveCommand);
				for (auto &tr : dieBKE->ActiveTransactions) {
					tr->statExecutionTime = dieBKE->Expected_finish_time - Simulator->Time();
				}
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				if (chipBKE->OngoingDieCMDTransfers.size() > 0)
				{
					performInterleavedCmdDataTransfer(targetChip, chipBKE->OngoingDieCMDTransfers.front());
					return;
				} else {
					chipBKE->Status = ChipStatus::WRITING;
					targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				}
				break;
			case NVDDR2_SimEventType::READ_DATA_TRANSFERRED:
				//DEBUG2("Chip " << targetChip->ChannelID << ", " << targetChip->ChipID << ", " << dieBKE->ActiveTransactions.front()->address.DieID << ": READ_DATA_TRANSFERRED ")
				targetChip->EndDataOutXfer(dieBKE->ActiveCommand);
				copy_read_data_to_transaction((NVMTransactionFlashRD*)dieBKE->ActiveTransfer, dieBKE->ActiveCommand);
	#if 0
				if (tr->ExecutionMode != ExecutionModeType::COPYBACK)
	#endif
				broadcastTransactionServicedSignal(dieBKE->ActiveTransfer);

				for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
					it != dieBKE->ActiveTransactions.end(); it++) {
					if ((*it) == dieBKE->ActiveTransfer) {
						dieBKE->ActiveTransactions.erase(it);
						break;
					}
				}
				dieBKE->ActiveTransfer = nullptr;
				if (dieBKE->ActiveTransactions.size() == 0) {
					dieBKE->ClearCommand();
				}

				chipBKE->WaitingReadTXCount--;
				if (chipBKE->No_of_active_dies == 0) {
					if (chipBKE->WaitingReadTXCount == 0) {
						chipBKE->Status = ChipStatus::IDLE;
					} else {
						chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;
					}
				}
				if (chipBKE->Status == ChipStatus::IDLE) {
					if (dieBKE->Suspended) {
						sendResumeCommandToChip(targetChip, chipBKE);
					}
				}
				targetChannel->SetStatus(BusChannelStatus::IDLE, targetChip);
				break;
			default:
				PRINT_ERROR("Unknown simulation event specified for NVMPHYONFINVDDR2!")
		}

		/* Copyback requests are prioritized over other type of requests since they need very short transfer time.
		In addition, they are just used for GC purpose. */
		if (WaitingCopybackWrites[channel_id].size() > 0) {
			DieBookKeepingEntry* waitingBKE = WaitingCopybackWrites[channel_id].front();
			targetChip = channels[channel_id]->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
			ChipBookKeepingEntry* waitingChipBKE = &bookKeepingTable[channel_id][targetChip->ChipID];
			if (waitingBKE->ActiveTransactions.size() > 1) {
				device_stats_.IssuedMultiplaneCopybackProgramCMD++;
				waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
			} else {
				device_stats_.IssuedCopybackProgramCMD++;
				waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
			}
			targetChip->StartCMDXfer();
			waitingChipBKE->Status = ChipStatus::CMD_IN;
			Simulator->RegisterSimEvent(Simulator->Time() + this->channels[channel_id]->Timing.ProgramCommandTime[waitingBKE->ActiveTransactions.size()],
				this, waitingBKE, (int)NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED);
			waitingChipBKE->OngoingDieCMDTransfers.push(waitingBKE);

			waitingBKE->Expected_finish_time = Simulator->Time() + this->channels[channel_id]->Timing.ProgramCommandTime[waitingBKE->ActiveTransactions.size()]
				+ targetChip->GetCommandExecutionLatencyForMode(waitingBKE->ActiveCommand->CommandCode, waitingBKE->ActiveCommand->Address[0].PageID, waitingBKE->ActiveCommand->Mode);
			if (waitingChipBKE->Expected_command_exec_finish_time < waitingBKE->Expected_finish_time) {
				waitingChipBKE->Expected_command_exec_finish_time = waitingBKE->Expected_finish_time;
			}

			WaitingCopybackWrites[channel_id].pop_front();
			channels[channel_id]->SetStatus(BusChannelStatus::BUSY, targetChip);

			return;
		} else if (WaitingMappingRead_TX[channel_id].size() > 0) {
			NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingMappingRead_TX[channel_id].front();
			WaitingMappingRead_TX[channel_id].PopFront();
			transferReadDataFromChip(&bookKeepingTable[channel_id][waitingTR->address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);

			return;
		} else if (WaitingReadTX[channel_id].size() > 0) {
			NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingReadTX[channel_id].front();
			WaitingReadTX[channel_id].PopFront();
			transferReadDataFromChip(&bookKeepingTable[channel_id][waitingTR->address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);

			return;
		} else if (WaitingGCRead_TX[channel_id].size() > 0) {
			NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingGCRead_TX[channel_id].front();
			WaitingGCRead_TX[channel_id].PopFront();
			transferReadDataFromChip(&bookKeepingTable[channel_id][waitingTR->address.ChipID],
				&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);
			return;
		}

		//If the execution reaches here, then the bus channel became idle
		broadcastChannelIdleSignal(channel_id);
	}

	inline void NVMPHYONFINVDDR2::handleReadySignalFromChip(void* context, NVM::FlashMemory::FlashChip* chip, NVM::FlashMemory::Flash_Command* command)
	{
		NVMPHYONFINVDDR2* self = static_cast<NVMPHYONFINVDDR2*>(context);
		ChipBookKeepingEntry *chipBKE = &self->bookKeepingTable[chip->ChannelID][chip->ChipID];
		DieBookKeepingEntry *dieBKE = &(chipBKE->Die_book_keeping_records[command->Address[0].DieID]);

		/* M1.3.  One callback is registered per chip regardless of protocol
		 * (FlashChip::ConnectToChipReadySignal takes one raw function
		 * pointer); branch here rather than registering a second one. */
		if (self->channels[chip->ChannelID]->ScaArbiter != nullptr) {
			handleReadySignalFromChipSCA(self, chip, command);
			return;
		}

		switch (command->CommandCode)
		{
		case CMD_READ_PAGE:
		case CMD_READ_PAGE_MULTIPLANE:
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished  read command")
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)//After finishing the last command, the chip state is changed
				chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;

			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
			{
				chipBKE->WaitingReadTXCount++;
				if (self->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
					self->transferReadDataFromChip(chipBKE, dieBKE, (*it));
				else
				{
					switch (dieBKE->ActiveTransactions.front()->source)
					{
					case Transaction_Source_Type::CACHE:
					case Transaction_Source_Type::USERIO:
						self->WaitingReadTX[chip->ChannelID].push_back((*it));
						break;
					case Transaction_Source_Type::GC_WL:
						self->WaitingGCRead_TX[chip->ChannelID].push_back((*it));
						break;
					case Transaction_Source_Type::MAPPING:
						self->WaitingMappingRead_TX[chip->ChannelID].push_back((*it));
						break;
					}
				}
			}
			break;
		case CMD_READ_PAGE_COPYBACK:
		case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)
				chipBKE->Status = ChipStatus::WAIT_FOR_COPYBACK_CMD;
			if (self->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
			{
				if (dieBKE->ActiveTransactions.size() > 1)
				{
					self->device_stats_.IssuedMultiplaneCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
				}
				else
				{
					self->device_stats_.IssuedCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
				}

				for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
					it != dieBKE->ActiveTransactions.end(); it++)
				{
					(*it)->statTransferTime += self->channels[chip->ChannelID]->Timing.ProgramCommandTime[dieBKE->ActiveTransactions.size()];
				}
				chip->StartCMDXfer();
				chipBKE->Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + self->channels[chip->ChannelID]->Timing.ProgramCommandTime[dieBKE->ActiveTransactions.size()],
					self, dieBKE, (int)NVDDR2_SimEventType::PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED);
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);
				self->channels[chip->ChannelID]->SetStatus(BusChannelStatus::BUSY, chip);

				dieBKE->Expected_finish_time = Simulator->Time() + self->channels[chip->ChannelID]->Timing.ProgramCommandTime[dieBKE->ActiveTransactions.size()]
					+ chip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time)
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
#if 0	
				//Copyback data should be read out in order to get rid of bit error propagation
				Simulator->RegisterEvent(Simulator->Time() + channels[targetChip->ChannelID]->Timing.ProgramCommandTime + channels[targetChip->ChannelID]->DataOutTransferTime(targetTransaction->SizeInByte),
					this, targetTransaction, (int)NVDDR2_SimEventType::READ_DATA_TRANSFERRED);
				targetTransaction->STAT_TransferTime += channels[targetChip->ChannelID]->DataOutTransferTime(targetTransaction->SizeInByte);
#endif
			}
			else self->WaitingCopybackWrites->push_back(dieBKE);
			break;
		case CMD_PROGRAM_PAGE:
		case CMD_PROGRAM_PAGE_MULTIPLANE:
		case CMD_PROGRAM_PAGE_ONE_SHOT:
		case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
		case CMD_PROGRAM_PAGE_COPYBACK:
		case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
		{
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished program command")
			int i = 0;
			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++, i++)
			{
				((NVMTransactionFlashWR*)(*it))->Content = command->Meta_data[i].LPA;
				self->broadcastTransactionServicedSignal(*it);
			}
			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			//Since the time required to send the resume command is very small, we ignore it
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					self->sendResumeCommandToChip(chip, chipBKE);
			break;
		}
		case CMD_ERASE_BLOCK:
		case CMD_ERASE_BLOCK_MULTIPLANE:
			DEBUG("Chip " << chip->ChannelID << ", " << chip->ChipID << ": finished erase command")
			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
				self->broadcastTransactionServicedSignal(*it);
			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			//Since the time required to send the resume command is very small, we ignore it
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					self->sendResumeCommandToChip(chip, chipBKE);
			break;
		default:
			break;
		}

		if (self->channels[chip->ChannelID]->GetStatus() == BusChannelStatus::IDLE)
			self->broadcastChannelIdleSignal(chip->ChannelID);
		else if (chipBKE->Status == ChipStatus::IDLE)
			self->broadcastChipIdleSignal(chip);
	}

	inline void NVMPHYONFINVDDR2::transferReadDataFromChip(ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr)
	{
		//DEBUG2("Chip " << tr->address.ChannelID << ", " << tr->address.ChipID << ": transfer read data started for LPA: " << tr->LPA)
		dieBKE->ActiveTransfer = tr;
		channels[tr->address.ChannelID]->Chips[tr->address.ChipID]->StartDataOutXfer();
		chipBKE->Status = ChipStatus::DATA_OUT;
		Simulator->RegisterSimEvent(Simulator->Time() + channels[tr->address.ChannelID]->DataOutTransferTime(tr->dataAndMetadataSizeInByte),
			this, dieBKE, (int)NVDDR2_SimEventType::READ_DATA_TRANSFERRED);

		tr->statTransferTime += channels[tr->address.ChannelID]->DataOutTransferTime(tr->dataAndMetadataSizeInByte);
		channels[tr->address.ChannelID]->SetStatus(BusChannelStatus::BUSY, channels[tr->address.ChannelID]->Chips[tr->address.ChipID]);
	}

	void NVMPHYONFINVDDR2::performInterleavedCmdDataTransfer(NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* bookKeepingEntry)
	{
		ONFIChannelBase* target_channel = channels[bookKeepingEntry->ActiveTransactions.front()->address.ChannelID];
		/*if (target_channel->Status == BusChannelStatus::BUSY)
			PRINT_ERROR("Requesting communication on a busy bus!")*/

		switch (bookKeepingEntry->ActiveTransactions.front()->type)
		{
			case Transaction_Type::READ:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				break;
			case Transaction_Type::WRITE:
				if (((NVMTransactionFlashWR*)bookKeepingEntry->ActiveTransactions.front())->RelatedRead == nullptr) {
					chip->StartCMDDataInXfer();
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_DATA_IN;
					Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
						this, bookKeepingEntry, (int)NVDDR2_SimEventType::PROGRAM_CMD_ADDR_DATA_TRANSFERRED);
				} else {
					chip->StartCMDXfer();
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
					Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime, this,
						bookKeepingEntry, (int)NVDDR2_SimEventType::READ_CMD_ADDR_TRANSFERRED);
				}
				break;
			case Transaction_Type::ERASE:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)NVDDR2_SimEventType::ERASE_SETUP_COMPLETED);
				break;
			default:
				PRINT_ERROR("NVMController_NVDDR2: Uknown flash transaction type!")
		}
		target_channel->SetStatus(BusChannelStatus::BUSY, chip);
	}

	inline void NVMPHYONFINVDDR2::sendResumeCommandToChip(NVM::FlashMemory::FlashChip* chip, ChipBookKeepingEntry* chipBKE)
	{
		//DEBUG2("Chip " << chip->ChannelID << ", " << chip->ChipID << ": resume command " )
		for (unsigned int i = 0; i < die_no_per_chip; i++) {
			DieBookKeepingEntry *dieBKE = &chipBKE->Die_book_keeping_records[i];
			if (!dieBKE->Suspended) { continue; }
			//Since the time required to send the resume command is very small, MQSim ignores it to simplify the simulation
			dieBKE->PrepareResume();
			chipBKE->PrepareResume();
			chip->Resume(dieBKE->ActiveCommand->Address[0].DieID);
			switch (dieBKE->ActiveCommand->CommandCode) {
				case CMD_READ_PAGE:
				case CMD_READ_PAGE_MULTIPLANE:
				case CMD_READ_PAGE_COPYBACK:
				case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
					chipBKE->Status = ChipStatus::READING;
					break;
				case CMD_PROGRAM_PAGE:
				case CMD_PROGRAM_PAGE_MULTIPLANE:
				case CMD_PROGRAM_PAGE_ONE_SHOT:
				case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
				case CMD_PROGRAM_PAGE_COPYBACK:
				case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
					chipBKE->Status = ChipStatus::WRITING;
					break;
				case CMD_ERASE_BLOCK:
				case CMD_ERASE_BLOCK_MULTIPLANE:
					chipBKE->Status = ChipStatus::ERASING;
					break;
			}

		}
	}
}

namespace SSD_Components {
	/* ===================================================================
	 * M1.3 Stage B: SCA dispatch/event integration.
	 *
	 * Every function below is reached ONLY when target_channel->ScaArbiter
	 * != nullptr (checked at the top of the public SendCommandToChip/
	 * ExecuteSimulatorEvent/handleReadySignalFromChip, which otherwise fall
	 * through to the Conventional code above, completely unchanged). They
	 * reuse the SAME DieBookKeepingEntry/ChipBookKeepingEntry bookkeeping,
	 * the SAME FlashChip/TSU integration points (StartCMDXfer/EndCMDXfer/
	 * StartCMDDataInXfer/EndCMDDataInXfer/StartDataOutXfer/EndDataOutXfer,
	 * GetCommandExecutionLatency, Suspend/Resume), and the SAME
	 * broadcastTransactionServicedSignal/broadcastChannelIdleSignal/
	 * broadcastChipIdleSignal mechanism as the Conventional path -- only
	 * which channel-level resource(s) are acquired/released, and how the
	 * write path's single event splits into two, differ.
	 *
	 * THE KEY SPLIT.  Conventional's PROGRAM_CMD_ADDR_DATA_TRANSFERRED is
	 * ONE event covering command+address+data-in, holding the single
	 * combined channel resource busy for that whole span. For SCA this is
	 * TWO events: CA_PROGRAM_CMD_ADDR_TRANSFERRED (command+address only,
	 * releases the CA bus) immediately starts the DQ-phase
	 * (startDataInBurstSCA), which completes with its own
	 * DQ_DATA_IN_TRANSFERRED event (releases the DQ bus). Between those two
	 * events, the CA bus is free for a DIFFERENT LUN's command/address --
	 * the entire reason SCA exists (ONFI 6.0 Sec 5.1).  Array-side command
	 * execution (FlashChip::GetCommandExecutionLatency,
	 * dieBKE->Expected_finish_time) still begins only once the data is
	 * fully loaded, exactly mirroring Conventional's own invariant, just
	 * triggered by DQ_DATA_IN_TRANSFERRED instead of the single combined
	 * event.
	 *
	 * TABLE 5-4 / SEC 5.13.1 SCOPE NOTE.  SCAChannelArbiter's
	 * HasOutstandingDQCommand/SetOutstandingDQCommand (Stage A) are called
	 * at the natural points below (set when a DQ-related command's data
	 * phase starts, cleared when it completes), but are NOT independently
	 * load-bearing for correctness at MQSim's existing granularity:
	 * DieBookKeepingEntry::Free already gates a die to at most one in-flight
	 * command of ANY kind (read, write, or erase) for the command's ENTIRE
	 * lifetime -- CA phase through array completion -- for every protocol,
	 * including Conventional, already. That is a STRICTLY TIGHTER
	 * restriction than Table 5-4's "no second DQ-related command to a LUN
	 * with one already outstanding", so the latter can never actually be
	 * violated under MQSim's current per-die single-in-flight-command model.
	 * The flag is still set/cleared here: it is independently tested in
	 * Stage A, documents the specification's own restriction explicitly
	 * rather than leaving it implicit, and remains available unchanged
	 * should a future TSU revision ever allow finer-grained per-die
	 * overlap. Per Table 5-4, Erase commands carry no modeled DQ burst in
	 * MQSim's existing granularity (Conventional's own EraseCommandTime has
	 * no data-transfer term for ANY protocol either), so this flag is never
	 * set for erase -- there is no erase data phase to track.
	 * =================================================================== */

	void NVMPHYONFINVDDR2::sendCommandToChipSCA(std::list<NVMTransactionFlash*>& transaction_list)
	{
		ONFIChannelBase* target_channel = channels[transaction_list.front()->address.ChannelID];
		NVM::FlashMemory::FlashChip* targetChip = target_channel->Chips[transaction_list.front()->address.ChipID];
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[transaction_list.front()->address.ChannelID][transaction_list.front()->address.ChipID];
		flash_die_ID_type die_id = transaction_list.front()->address.DieID;
		DieBookKeepingEntry* dieBKE = &chipBKE->Die_book_keeping_records[die_id];

		if (target_channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::BUSY
			&& !target_channel->ScaArbiter->CABusOwnedBy(targetChip->ChipID, die_id)
			&& chipBKE->OngoingDieCMDTransfers.size() == 0) {
			PRINT_ERROR("SCA CA bus " << target_channel->ChannelID << ": starting communication on a busy CA bus!");
		}

		sim_time_type suspendTime = 0;
		if (!dieBKE->Free) {
			if (transaction_list.front()->suspendRequired) {
				switch (dieBKE->ActiveTransactions.front()->type) {
					case Transaction_Type::WRITE:
						device_stats_.IssuedSuspendProgramCMD++;
						suspendTime = target_channel->ScaTiming->SuspendCANDTime + targetChip->GetSuspendProgramTime();
						break;
					case Transaction_Type::ERASE:
						device_stats_.IssuedSuspendEraseCMD++;
						suspendTime = target_channel->ScaTiming->SuspendCANDTime + targetChip->GetSuspendEraseTime();
						break;
					default:
						PRINT_ERROR("Read suspension is not supported!")
				}
				targetChip->Suspend(transaction_list.front()->address.DieID);
				dieBKE->PrepareSuspend();
				chipBKE->PrepareSuspend();
			} else {
				PRINT_ERROR("Channel " << transaction_list.front()->address.ChannelID
					<< ", chip " << transaction_list.front()->address.ChipID
					<< ", die " << transaction_list.front()->address.DieID
					<< ": a " << (transaction_list.front()->type == Transaction_Type::READ ? "read"
						: transaction_list.front()->type == Transaction_Type::WRITE ? "write" : "erase")
					<< " command was issued to a die that is already busy, and the command"
					" does not request suspension. The scheduler must re-check that the die"
					" is available immediately before issuing.")
			}
		}

		dieBKE->Free = false;
		dieBKE->ActiveCommand = new NVM::FlashMemory::Flash_Command();
		for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
			it != transaction_list.end(); it++) {
			dieBKE->ActiveTransactions.push_back(*it);
			dieBKE->ActiveCommand->Address.push_back((*it)->address);
			dieBKE->ActiveCommand->Mode = (*it)->Mode;
			NVM::FlashMemory::PageMetadata metadata;
			metadata.LPA = (*it)->LPA;
			dieBKE->ActiveCommand->Meta_data.push_back(metadata);
		}

		switch (transaction_list.front()->type) {
			case Transaction_Type::READ:
			{
				for (NVMTransactionFlash* tx : transaction_list) {
					switch (tx->source) {
						case Transaction_Source_Type::USERIO:
						case Transaction_Source_Type::CACHE:
							device_stats_.IssuedUserIOReadTransaction++; break;
						case Transaction_Source_Type::GC_WL:
							device_stats_.IssuedGCReadTransaction++; break;
						case Transaction_Source_Type::MAPPING:
							device_stats_.IssuedMappingReadTransaction++; break;
					}
				}
				if (transaction_list.size() == 1) {
					device_stats_.IssuedSingleReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE;
				} else {
					device_stats_.IssuedMultiplaneReadCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_MULTIPLANE;
				}
				const sim_time_type ca_time = target_channel->ScaTiming->ReadCANDTime[transaction_list.size()];
				for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->statTransferTime += ca_time;
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + ca_time;
					Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + ca_time, this,
						dieBKE, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + ca_time;
					chipBKE->Last_transfer_finish_time += suspendTime + ca_time;
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);

				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			}
			case Transaction_Type::WRITE:
			{
				for (NVMTransactionFlash* tx : transaction_list) {
					switch (tx->source) {
						case Transaction_Source_Type::USERIO:
						case Transaction_Source_Type::CACHE:
							device_stats_.IssuedUserIOProgramTransaction++; break;
						case Transaction_Source_Type::GC_WL:
							device_stats_.IssuedGCProgramTransaction++; break;
						case Transaction_Source_Type::MAPPING:
							device_stats_.IssuedMappingProgramTransaction++; break;
					}
				}

				if (((NVMTransactionFlashWR*)transaction_list.front())->ExecutionMode == WriteExecutionModeType::SIMPLE) {
					int cmd_time_index = static_cast<int>(transaction_list.size());
					bool isOneShotProgram = ((NVMTransactionFlashWR*)transaction_list.front())->IsOneShotProgram;
					if (isOneShotProgram) {
						int involvedPlanes = 0;
						/* See FlashChip.cpp's own identical fix comment --
						 * same sentinel-via-signed/unsigned-mismatch pattern,
						 * same explicit "seen yet" flag fix. */
						bool haveLastPlaneId = false;
						flash_plane_ID_type lastPlaneId = 0;
						for (auto tr : transaction_list) {
							if (!haveLastPlaneId || tr->address.PlaneID != lastPlaneId) {
								lastPlaneId = tr->address.PlaneID;
								haveLastPlaneId = true;
								involvedPlanes++;
							}
						}
						cmd_time_index = involvedPlanes;
						if (involvedPlanes == 1) {
							device_stats_.IssuedSinglePlaneOneShotProgramCMD++;
							dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_ONE_SHOT;
						} else {
							device_stats_.IssuedMultiplaneOneShotProgramCMD++;
							dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE;
						}
					} else if (transaction_list.size() == 1) {
						device_stats_.IssuedSingleProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE;
					} else {
						device_stats_.IssuedMultiplaneProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_MULTIPLANE;
					}

					const sim_time_type ca_time = target_channel->ScaTiming->ProgramCANDTime[cmd_time_index];
					/* Transfer-time stat here is CA time only; the DQ
					 * (data-in) portion is added separately once the data
					 * phase actually runs (startDataInBurstSCA) -- unlike
					 * Conventional, which adds both at dispatch time
					 * because they are one combined event there. */
					for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->statTransferTime += ca_time;
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDXfer(); // CA-only: no data moves yet
						chipBKE->Status = ChipStatus::CMD_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + ca_time;
						Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + ca_time, this,
							dieBKE, (int)SCA_SimEventType::CA_PROGRAM_CMD_ADDR_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + ca_time;
						chipBKE->Last_transfer_finish_time += suspendTime + ca_time;
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);
					/* dieBKE->Expected_finish_time intentionally NOT set
					 * yet: array execution has not started (data not
					 * loaded). Set in the DQ_DATA_IN_TRANSFERRED handler
					 * once it has. */
				} else {
					/* Copyback write: CA-only dispatch, same shape as read
					 * -- the data came from the earlier copyback READ,
					 * already resident in the NAND's internal cache
					 * register, not from the host over the DQ bus.
					 * Conventional's own copyback-write dispatch is ALSO
					 * CA-only for the same reason (see its
					 * CMD_READ_PAGE_COPYBACK* case above). */
					if (transaction_list.size() == 1) {
						device_stats_.IssuedCopybackReadCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK;
					} else {
						device_stats_.IssuedMultiplaneCopybackProgramCMD++;
						dieBKE->ActiveCommand->CommandCode = CMD_READ_PAGE_COPYBACK_MULTIPLANE;
					}
					const sim_time_type ca_time = target_channel->ScaTiming->ReadCANDTime[transaction_list.size()];
					for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
						it != transaction_list.end(); it++) {
						(*it)->statTransferTime += ca_time;
					}
					if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
						targetChip->StartCMDXfer();
						chipBKE->Status = ChipStatus::CMD_IN;
						chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + ca_time;
						Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + ca_time, this,
							dieBKE, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
					} else {
						dieBKE->DieInterleavedTime = suspendTime + ca_time;
						chipBKE->Last_transfer_finish_time += suspendTime + ca_time;
					}
					chipBKE->OngoingDieCMDTransfers.push(dieBKE);
					dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
					if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
						chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
					}
				}
				break;
			}
			case Transaction_Type::ERASE:
			{
				if (transaction_list.size() == 1) {
					device_stats_.IssuedEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK;
				} else {
					device_stats_.IssuedMultiplaneEraseCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_ERASE_BLOCK_MULTIPLANE;
				}
				const sim_time_type ca_time = target_channel->ScaTiming->EraseCANDTime[transaction_list.size()];
				for (std::list<NVMTransactionFlash*>::iterator it = transaction_list.begin();
					it != transaction_list.end(); it++) {
					(*it)->statTransferTime += ca_time;
				}
				if (chipBKE->OngoingDieCMDTransfers.size() == 0) {
					targetChip->StartCMDXfer();
					chipBKE->Status = ChipStatus::CMD_IN;
					chipBKE->Last_transfer_finish_time = Simulator->Time() + suspendTime + ca_time;
					Simulator->RegisterSimEvent(Simulator->Time() + suspendTime + ca_time, this,
						dieBKE, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
				} else {
					dieBKE->DieInterleavedTime = suspendTime + ca_time;
					chipBKE->Last_transfer_finish_time += suspendTime + ca_time;
				}
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);
				dieBKE->Expected_finish_time = chipBKE->Last_transfer_finish_time + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				break;
			}
			default:
				throw std::invalid_argument("NVMPHYONFINVDDR2 (SCA): Unhandled event specified!");
		}

		target_channel->ScaArbiter->AcquireCABus(targetChip->ChipID, die_id);
	}

	void NVMPHYONFINVDDR2::performInterleavedCmdDataTransferSCA(NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* bookKeepingEntry)
	{
		ONFIChannelBase* target_channel = channels[bookKeepingEntry->ActiveTransactions.front()->address.ChannelID];
		flash_die_ID_type die_id = bookKeepingEntry->ActiveTransactions.front()->address.DieID;

		switch (bookKeepingEntry->ActiveTransactions.front()->type)
		{
			case Transaction_Type::READ:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
				break;
			case Transaction_Type::WRITE:
				if (((NVMTransactionFlashWR*)bookKeepingEntry->ActiveTransactions.front())->RelatedRead == nullptr) {
					chip->StartCMDXfer(); // CA-only, mirrors sendCommandToChipSCA's own program dispatch
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
					Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
						this, bookKeepingEntry, (int)SCA_SimEventType::CA_PROGRAM_CMD_ADDR_TRANSFERRED);
				} else {
					chip->StartCMDXfer();
					bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
					Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime, this,
						bookKeepingEntry, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
				}
				break;
			case Transaction_Type::ERASE:
				chip->StartCMDXfer();
				bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + bookKeepingEntry->DieInterleavedTime,
					this, bookKeepingEntry, (int)SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED);
				break;
			default:
				PRINT_ERROR("NVMPHYONFINVDDR2 (SCA): Uknown flash transaction type!")
		}
		target_channel->ScaArbiter->AcquireCABus(chip->ChipID, die_id);
	}

	void NVMPHYONFINVDDR2::startDataInBurstSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE)
	{
		flash_die_ID_type die_id = dieBKE->ActiveTransactions.front()->address.DieID;
		if (!channel->ScaArbiter->StartOrResumeDQBurst(chip->ChipID, die_id)) {
			/* Sec 5.9.2: a different LUN currently owns an ACTIVE burst.
			 * This one must wait for the DQ bus to free -- queued exactly
			 * like WaitingCopybackWrites queues a CA-phase start that could
			 * not acquire the CA bus immediately. Drained from
			 * executeSimulatorEventSCA's tail whenever the DQ bus becomes
			 * IDLE; this is "no permanently stranded commands" at the
			 * dispatch-engine level. */
			WaitingDataInSCA[chip->ChannelID].push_back(dieBKE);
			return;
		}
		channel->ScaArbiter->SetOutstandingDQCommand(chip->ChipID, die_id, true);

		/* M1.5a (Gate 1 finding F3).  tCDL (ONFI 6.0 Table 5-9) is measured
		 * from the 12h command's own final CA_CLK edge, NOT from SCE's --
		 * Fig 5-29's own tCDL bracket spans from 12h's completion THROUGH
		 * the entire SCE packet to just before the data burst, i.e. SCE's
		 * own duration is already nested inside the 400ns tCDL window, not
		 * an additional delay stacked after it. The data-in burst's
		 * earliest legal start is therefore the MAXIMUM of three
		 * independent absolute deadlines, never a sum:
		 *   - tcdl_deadline:  12h's completion + t_CDL -- the nominal case.
		 *   - sce_deadline:   SCE's ACTUAL completion + t_SCD + t_WPRE2 --
		 *                     binds instead whenever SCE itself was delayed
		 *                     past the nominal tCDL window by CA contention
		 *                     (Stage 4's explicit contended case).
		 *   - now:            this function cannot schedule anything
		 *                     earlier than the instant it is actually
		 *                     running, which is later than both of the
		 *                     above whenever THIS call is itself a retry
		 *                     from WaitingDataInSCA (DQ-bus contention,
		 *                     i.e. StartOrResumeDQBurst above only just
		 *                     succeeded).
		 * ProgramCAPhaseEndTime/SceCompletionTime are both INVALID_TIME for
		 * anything that never goes through a SIMPLE program's SCE phase
		 * (this function is only ever reached from CA_SCE_TRANSFERRED's
		 * write branch, so both are always real timestamps here). */
		const sim_time_type now = Simulator->Time();
		const sim_time_type tcdl_deadline = dieBKE->ProgramCAPhaseEndTime + channel->ScaTiming->t_CDL;
		const sim_time_type sce_deadline = dieBKE->SceCompletionTime + channel->ScaTiming->t_SCD + channel->ScaTiming->t_WPRE2;
		const sim_time_type data_start = std::max(std::max(tcdl_deadline, sce_deadline), now);

		sim_time_type data_transfer_time = 0;
		for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
			it != dieBKE->ActiveTransactions.end(); it++) {
			/* The setup portion credited here is the ACTUAL elapsed time
			 * from "now" to the data burst's real start (data_start - now),
			 * not the nominal t_CDL -- so a contended SCE that pushed
			 * data_start out past the nominal tCDL deadline is reflected
			 * honestly in the stat, matching Conventional's own convention
			 * of reporting the full command-to-data-loaded span (see the
			 * M1.4a rationale this replaces). */
			(*it)->statTransferTime += (data_start - now)
				+ channel->DataInTransferTimeSCA((*it)->dataAndMetadataSizeInByte);
			data_transfer_time += channel->DataInTransferTimeSCA((*it)->dataAndMetadataSizeInByte);
		}
		chip->StartCMDDataInXfer();
		bookKeepingTable[chip->ChannelID][chip->ChipID].Status = ChipStatus::CMD_DATA_IN;
		Simulator->RegisterSimEvent(data_start + data_transfer_time,
			this, dieBKE, (int)SCA_SimEventType::DQ_DATA_IN_TRANSFERRED);
	}

	sim_time_type NVMPHYONFINVDDR2::scheduleCAPhase(ONFIChannelBase* channel, flash_chip_ID_type chipId,
		flash_die_ID_type dieId, sim_time_type packet_cost)
	{
		const sim_time_type now = Simulator->Time();
		SCAChannelArbiter* arbiter = channel->ScaArbiter;
		sim_time_type completion;
		if (arbiter->IsImmediateContinuation(chipId, dieId, now)) {
			completion = now + packet_cost;
		} else {
			const sim_time_type earliest = arbiter->EarliestLegalReassertionTime(chipId, dieId,
				channel->ScaTiming->CAWindowTurnaround_ns);
			const sim_time_type start = std::max(now, earliest);
			completion = start + channel->ScaTiming->t_CELCLK + packet_cost;
		}
		arbiter->AcquireCABus(chipId, dieId);
		return completion;
	}

	void NVMPHYONFINVDDR2::startReadColumnChangeSCA(ONFIChannelBase* channel, ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr)
	{
		/* M1.4a.  ONFI 6.0 Sec 5.9.6: mandatory, unconditional (applies
		 * even to a single-plane read) -- see SCATimingProfile.h's class
		 * comment for the full citation and the derivation of the "6
		 * packets" duration. Gated on the CA bus, exactly like every
		 * other CA-phase dispatch; this function is only ever called once
		 * the CA bus has already been observed IDLE (by its own two call
		 * sites: handleReadySignalFromChipSCA right after array-read
		 * completes, and drainSCAChannelTail's WaitingColumnChangeSCA
		 * drain), so there is no busy-check/queue branch here -- unlike
		 * transferReadDataFromChipSCA's defensive DQ-bus re-check, which
		 * guards against a DQ burst starting on another LUN in the
		 * instant between that function's own callers checking and
		 * calling it (no such race exists here: nothing else can
		 * interleave between a caller's GetCABusStatus() check and this
		 * call within the same, single-threaded event handler). */
		(void)chipBKE;
		/* M1.4a.  Parameters MUST be a DieBookKeepingEntry*, not a raw
		 * NVMTransactionFlash*: the PUBLIC ExecuteSimulatorEvent (called
		 * directly by the Engine, before protocol dispatch) unconditionally
		 * casts ev->Parameters to DieBookKeepingEntry* and dereferences it
		 * to find the event's channel, for EVERY event type, SCA or
		 * Conventional -- there is no earlier hook to special-case a
		 * differently-typed Parameters pointer. So the specific
		 * transaction this CA phase is for is carried via
		 * PendingColumnChangeTransfer (see NVMPHYBookKeeping.h), the same
		 * way DQ_DATA_OUT_TRANSFERRED already carries it via
		 * ActiveTransfer -- kept as a SEPARATE field because a multiplane
		 * read can have one transaction's column-change in flight on the
		 * CA bus while another (same die) has its data-out in flight on
		 * the DQ bus at once. */
		dieBKE->PendingColumnChangeTransfer = tr;
		/* M1.5a.  Gate 1 findings F1/F2: packet_cost is the packet
		 * transmission alone; scheduleCAPhase decides whether a fresh
		 * tCELCLK (plus the tCLKLCE+tCEH2 turnaround floor) also applies,
		 * from the CA selection-window state alone -- this call site
		 * supplies no continuation hint of its own. The preceding array
		 * read (tR) always leaves a real elapsed gap since this LUN's
		 * initial command/address phase released the CA bus, so this is
		 * unconditionally a FRESH selection in practice; the mechanism is
		 * nonetheless the same uniform one every CA phase below uses. */
		const sim_time_type packet_cost =
			channel->ScaTiming->ColumnChangeResolvedPacketCount * channel->ScaTiming->CAPacketTime_ns;
		const sim_time_type now = Simulator->Time();
		const sim_time_type completion = scheduleCAPhase(channel, tr->address.ChipID, tr->address.DieID, packet_cost);
		Simulator->RegisterSimEvent(completion, this, dieBKE, (int)SCA_SimEventType::CA_READ_COLUMN_CHANGE_TRANSFERRED);
		tr->statTransferTime += completion - now;
	}

	void NVMPHYONFINVDDR2::transferReadDataFromChipSCA(ONFIChannelBase* channel, ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr)
	{
		flash_die_ID_type die_id = tr->address.DieID;
		/* M1.4b.  SCAChannelArbiter tracks DQ-bus ownership at (chip,die)
		 * granularity -- it has no notion of which TRANSACTION within a
		 * die's own bundle owns an in-flight burst, because the real
		 * protocol never needs one (a LUN can only have one burst at a
		 * time). A multiplane read's second transaction can now reach
		 * here (via its own column-change+SCE phases) WHILE the first
		 * transaction's burst is still active on the SAME die: the
		 * arbiter's StartOrResumeDQBurst would then see "already ACTIVE,
		 * owned by MY OWN (chip,die)" and incorrectly treat this as a
		 * legal resume rather than a collision. dieBKE->ActiveTransfer is
		 * the dispatch-level truth of "a burst for THIS die is already in
		 * flight" (non-null exactly between StartOrResumeDQBurst
		 * succeeding and the matching DQ_DATA_OUT_TRANSFERRED moving it to
		 * PendingSCTTransfer), so it is checked FIRST, before ever asking
		 * the arbiter -- the same queue-and-retry path as a genuinely
		 * different-LUN collision. */
		if (dieBKE->ActiveTransfer != nullptr || !channel->ScaArbiter->StartOrResumeDQBurst(tr->address.ChipID, die_id)) {
			/* Defensive: this is only called once the DQ bus was just
			 * observed IDLE, so this should not normally trigger, but a
			 * command is re-queued rather than silently dropped if it does
			 * -- consistent with "no stranded commands". */
			switch (tr->source) {
				case Transaction_Source_Type::CACHE:
				case Transaction_Source_Type::USERIO:
					WaitingReadTX[tr->address.ChannelID].push_back(tr); break;
				case Transaction_Source_Type::GC_WL:
					WaitingGCRead_TX[tr->address.ChannelID].push_back(tr); break;
				case Transaction_Source_Type::MAPPING:
					WaitingMappingRead_TX[tr->address.ChannelID].push_back(tr); break;
			}
			return;
		}
		channel->ScaArbiter->SetOutstandingDQCommand(tr->address.ChipID, die_id, true);

		dieBKE->ActiveTransfer = tr;
		channel->Chips[tr->address.ChipID]->StartDataOutXfer();
		chipBKE->Status = ChipStatus::DATA_OUT;
		const sim_time_type burst = (sim_time_type)channel->DataOutTransferTimeSCA(tr->dataAndMetadataSizeInByte);
		Simulator->RegisterSimEvent(Simulator->Time() + channel->ScaTiming->ReadDataOutSetupTime + burst,
			this, dieBKE, (int)SCA_SimEventType::DQ_DATA_OUT_TRANSFERRED);
		tr->statTransferTime += channel->ScaTiming->ReadDataOutSetupTime + burst;
	}

	void NVMPHYONFINVDDR2::startProgramConfirmSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE)
	{
		/* M1.4a.  ONFI 6.0 Table 5-1/6-2 Note 2: mandatory 10h confirm,
		 * once per command (not per plane), after the DQ data-in burst
		 * terminates (SIMPLE program) or after the CA phase completes
		 * (copyback-write, which has no DQ phase) -- see both call sites
		 * in executeSimulatorEventSCA. Queues on WaitingProgramConfirmSCA,
		 * exactly like WaitingCopybackWrites/WaitingDataInSCA, if the CA
		 * bus is owned by a different LUN; drained from
		 * drainSCAChannelTail. */
		flash_die_ID_type die_id = dieBKE->ActiveTransactions.front()->address.DieID;
		if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::BUSY
			&& !channel->ScaArbiter->CABusOwnedBy(chip->ChipID, die_id)) {
			WaitingProgramConfirmSCA[chip->ChannelID].push_back(dieBKE);
			return;
		}
		/* M1.5a.  Gate 1 finding F1: when this runs as a direct, same-
		 * instant continuation of SCT's own just-completed CA phase for
		 * THIS SAME LUN (the common SIMPLE-program case -- Fig 5-16's own
		 * "SCP/SCT Packet, Next packet" shares one CA_CE# selection
		 * window), scheduleCAPhase's state-derived classification charges
		 * only the confirm packet's own transmission time, no fresh
		 * tCELCLK -- resolving the 20ns-per-command overcount Gate 1
		 * quantified. A copyback-write's confirm, which likewise follows
		 * directly from its own CA phase with no SCE/SCT in between, gets
		 * the identical treatment for the identical reason. A confirm
		 * drained from WaitingProgramConfirmSCA above (this LUN had to
		 * wait for a DIFFERENT LUN) is never a same-instant continuation of
		 * its OWN prior release, so it correctly pays the fresh charge. */
		const sim_time_type packet_cost = channel->ScaTiming->CAPacketTime_ns;
		const sim_time_type now = Simulator->Time();
		const sim_time_type completion = scheduleCAPhase(channel, chip->ChipID, die_id, packet_cost);
		for (auto tr : dieBKE->ActiveTransactions) {
			tr->statTransferTime += completion - now;
		}
		Simulator->RegisterSimEvent(completion, this, dieBKE, (int)SCA_SimEventType::CA_PROGRAM_CONFIRM_TRANSFERRED);
	}

	namespace { bool isSCAReadCommand(NVM::FlashMemory::Flash_Command* command) {
		return command->CommandCode == CMD_READ_PAGE || command->CommandCode == CMD_READ_PAGE_MULTIPLANE;
	} }

	void NVMPHYONFINVDDR2::startSCESCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE)
	{
		/* M1.4b.  ONFI 6.0 Table 5-3/5-1: SCE is itself a CA packet, issued
		 * after the pre-DQ CA phase (12h for program; the Change Read
		 * Column Enhanced phase for read) and before the DQ burst it
		 * starts/resumes. CA-bus gated, queuing on WaitingSCESCA exactly
		 * like every other "needs the CA bus now" dispatch in this file.
		 * Stat accounting: for read, only the ONE transaction this phase
		 * is actually for (PendingColumnChangeTransfer) is credited --
		 * crediting the whole bundle here would double-count once each
		 * OTHER transaction's own, later SCE phase runs; for write, the
		 * whole bundle is credited together, same as every other
		 * program-dispatch stat site. */
		flash_die_ID_type die_id = dieBKE->ActiveTransactions.front()->address.DieID;
		if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::BUSY
			&& !channel->ScaArbiter->CABusOwnedBy(chip->ChipID, die_id)) {
			WaitingSCESCA[chip->ChannelID].push_back(dieBKE);
			return;
		}
		/* M1.5a.  Direct from the preceding command/address (or, for read,
		 * Change Read Column Enhanced) phase, SCE is a same-instant,
		 * same-LUN continuation of that phase's own just-released CA
		 * selection window -- no fresh tCELCLK (Fig 5-29's own "12h | SCE"
		 * and Fig 5-18's touching "Change Read Column Enhanced | SCE"
		 * boxes agree with this). Drained from WaitingSCESCA (a different
		 * LUN held the bus in between) correctly pays the fresh charge
		 * instead, via the same state-derived classification. */
		const sim_time_type packet_cost = channel->ScaTiming->CAPacketTime_ns;
		const sim_time_type now = Simulator->Time();
		const sim_time_type completion = scheduleCAPhase(channel, chip->ChipID, die_id, packet_cost);
		/* M1.5a (Gate 1 finding F3).  Recorded unconditionally (harmless
		 * for read, which never reads it back): startDataInBurstSCA anchors
		 * the program data-in burst's earliest legal start against THIS
		 * timestamp -- SCE's actual completion, whether immediate or
		 * delayed by CA contention -- not against "now" at whatever later
		 * point that function happens to run. */
		dieBKE->SceCompletionTime = completion;
		if (isSCAReadCommand(dieBKE->ActiveCommand)) {
			dieBKE->PendingColumnChangeTransfer->statTransferTime += completion - now;
		} else {
			for (auto tr : dieBKE->ActiveTransactions) {
				tr->statTransferTime += completion - now;
			}
		}
		Simulator->RegisterSimEvent(completion, this, dieBKE, (int)SCA_SimEventType::CA_SCE_TRANSFERRED);
	}

	void NVMPHYONFINVDDR2::startSCTSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE)
	{
		/* M1.4b.  ONFI 6.0 Table 5-3/5-1: SCT is itself a CA packet, issued
		 * once the DQ burst it is terminating has finished transferring
		 * (TerminateDQBurst already released the DQ bus at that point --
		 * SCT uses CA[1:0], not DQ, so it does not gate DQ-bus release
		 * timing, only what may happen AFTER it: the 10h confirm for
		 * write, finalization for read). CA-bus gated, queuing on
		 * WaitingSCTSCA. Stat accounting mirrors startSCESCA's: read
		 * credits only PendingSCTTransfer, write credits the whole
		 * bundle. */
		flash_die_ID_type die_id = dieBKE->ActiveTransactions.front()->address.DieID;
		if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::BUSY
			&& !channel->ScaArbiter->CABusOwnedBy(chip->ChipID, die_id)) {
			WaitingSCTSCA[chip->ChannelID].push_back(dieBKE);
			return;
		}
		/* M1.5a.  SCT always follows a nonzero-duration DQ data burst since
		 * this same LUN's SCE released the CA bus, so this is always a
		 * FRESH selection in practice (Fig 5-16/17's own separate "SCP/SCT
		 * Packet" box) -- scheduleCAPhase's classification agrees without
		 * needing a special case here. */
		const sim_time_type packet_cost = channel->ScaTiming->CAPacketTime_ns;
		const sim_time_type now = Simulator->Time();
		const sim_time_type completion = scheduleCAPhase(channel, chip->ChipID, die_id, packet_cost);
		if (isSCAReadCommand(dieBKE->ActiveCommand)) {
			dieBKE->PendingSCTTransfer->statTransferTime += completion - now;
		} else {
			for (auto tr : dieBKE->ActiveTransactions) {
				tr->statTransferTime += completion - now;
			}
		}
		Simulator->RegisterSimEvent(completion, this, dieBKE, (int)SCA_SimEventType::CA_SCT_TRANSFERRED);
	}

	void NVMPHYONFINVDDR2::executeSimulatorEventSCA(MQSimEngine::SimEvent* ev)
	{
		DieBookKeepingEntry* dieBKE = (DieBookKeepingEntry*)ev->Parameters;
		flash_channel_ID_type channel_id = dieBKE->ActiveTransactions.front()->address.ChannelID;
		ONFIChannelBase* targetChannel = channels[channel_id];
		NVM::FlashMemory::FlashChip* targetChip = targetChannel->Chips[dieBKE->ActiveTransactions.front()->address.ChipID];
		ChipBookKeepingEntry* chipBKE = &bookKeepingTable[channel_id][targetChip->ChipID];
		flash_die_ID_type die_id = dieBKE->ActiveTransactions.front()->address.DieID;

		switch ((SCA_SimEventType)ev->Type) {
			case SCA_SimEventType::CA_CMD_ADDR_TRANSFERRED:
			{
				targetChip->EndCMDXfer(dieBKE->ActiveCommand);
				for (auto tr : dieBKE->ActiveTransactions) {
					tr->statExecutionTime = dieBKE->Expected_finish_time - Simulator->Time();
				}
				chipBKE->OngoingDieCMDTransfers.pop();
				chipBKE->No_of_active_dies++;
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					performInterleavedCmdDataTransferSCA(targetChip, chipBKE->OngoingDieCMDTransfers.front());
				} else {
					switch (dieBKE->ActiveCommand->CommandCode) {
						case CMD_ERASE_BLOCK:
						case CMD_ERASE_BLOCK_MULTIPLANE:
							chipBKE->Status = ChipStatus::ERASING;
							break;
						default:
							chipBKE->Status = ChipStatus::READING;
							break;
					}
				}
				break;
			}
			case SCA_SimEventType::CA_READ_COLUMN_CHANGE_TRANSFERRED:
			{
				/* M1.4b.  ONFI 6.0 Sec 5.9.6's column-change phase has
				 * completed; the mandatory SCE packet (Table 5-3/5-1) comes
				 * next, not the DQ burst directly -- startSCESCA is CA-bus
				 * gated and its own completion is what finally calls
				 * transferReadDataFromChipSCA. dieBKE->PendingColumnChangeTransfer
				 * (set by startReadColumnChangeSCA) still holds the specific
				 * transaction this phase is for. */
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				startSCESCA(targetChannel, targetChip, dieBKE);
				break;
			}
			case SCA_SimEventType::CA_PROGRAM_CMD_ADDR_TRANSFERRED:
			{
				/* FlashChip::EndCMDXfer/EndCMDDataInXfer BOTH unconditionally
				 * call startCommandExecution(), which must fire EXACTLY ONCE
				 * per command (it registers the die's COMMAND_FINISHED event
				 * and flips the die BUSY). A SIMPLE program's data has not
				 * been loaded yet at this point -- calling either here would
				 * start array execution before the DQ phase even runs, and
				 * then AGAIN when that DQ phase legitimately completes
				 * (DQ_DATA_IN_TRANSFERRED below), corrupting the die's
				 * bookkeeping with two COMMAND_FINISHED events for one
				 * command. So neither is called here for that case; the one
				 * legitimate startCommandExecution call happens at
				 * DQ_DATA_IN_TRANSFERRED instead.
				 *
				 * Copyback-write is different: it has NO DQ phase at all
				 * (the data came from an earlier copyback READ, already in
				 * the chip's cache register -- see sendCommandToChipSCA's
				 * and handleReadySignalFromChipSCA's copyback dispatch).
				 * M1.4a: both branches now funnel into startProgramConfirmSCA
				 * (simple program reaches it indirectly, via
				 * startDataInBurstSCA -> DQ_DATA_IN_TRANSFERRED, below;
				 * copyback-write reaches it directly here, since it has no
				 * DQ phase to wait for) -- array execution starts in
				 * exactly ONE place (CA_PROGRAM_CONFIRM_TRANSFERRED), after
				 * the mandatory 10h confirm Table 6-2 Note 2 requires for
				 * BOTH "Program or Copyback". */
				const bool isCopyback =
					(dieBKE->ActiveCommand->CommandCode == CMD_PROGRAM_PAGE_COPYBACK
					 || dieBKE->ActiveCommand->CommandCode == CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE);
				chipBKE->OngoingDieCMDTransfers.pop();
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				if (chipBKE->OngoingDieCMDTransfers.size() > 0) {
					performInterleavedCmdDataTransferSCA(targetChip, chipBKE->OngoingDieCMDTransfers.front());
				}
				if (isCopyback) {
					/* Copyback has no DQ phase and so no SCE/SCT either --
					 * 10h directly confirms it, unchanged from M1.4a. */
					startProgramConfirmSCA(targetChannel, targetChip, dieBKE);
				} else {
					/* M1.5a (Gate 1 finding F3).  Recorded here -- the exact
					 * simulated instant the 12h command's own CA phase
					 * completed -- because ONFI 6.0 Table 5-9's tCDL row is
					 * measured from this event ("Program/Change Row Address
					 * 12h command last CA_CLK edge to start of DIN burst"),
					 * not from SCE's own, separately-timed completion.
					 * startDataInBurstSCA reads it back once SCE finishes. */
					dieBKE->ProgramCAPhaseEndTime = Simulator->Time();
					/* M1.4b: the mandatory SCE packet comes next, not the DQ
					 * burst directly -- startSCESCA is CA-bus gated (a
					 * different LUN's command/address may dispatch in the
					 * interim, consistent with Table 6-2 Note 5) and its
					 * own completion is what finally calls
					 * startDataInBurstSCA. */
					startSCESCA(targetChannel, targetChip, dieBKE);
				}
				break;
			}
			case SCA_SimEventType::DQ_DATA_IN_TRANSFERRED:
			{
				/* M1.4b: the data-in burst has just finished transferring,
				 * which is what frees the DQ bus (TerminateDQBurst, as
				 * before -- SCT uses separate CA[1:0] pins, so it does not
				 * gate DQ-bus release timing). But the mandatory SCT CA
				 * packet (Table 5-1: "...SCT-LUNSel(opt)-10h-tPROG") still
				 * has to be issued before the 10h confirm; startSCTSCA is
				 * CA-bus gated and its own completion (branching by
				 * CommandCode) is what calls startProgramConfirmSCA. Array
				 * execution still does not start here -- see
				 * CA_PROGRAM_CONFIRM_TRANSFERRED below. */
				targetChannel->ScaArbiter->TerminateDQBurst(targetChip->ChipID, die_id);
				targetChannel->ScaArbiter->SetOutstandingDQCommand(targetChip->ChipID, die_id, false);
				startSCTSCA(targetChannel, targetChip, dieBKE);
				break;
			}
			case SCA_SimEventType::DQ_DATA_OUT_TRANSFERRED:
			{
				/* M1.4b: the data-out burst has just finished transferring
				 * (DQ bus freed, as before), but the mandatory SCT CA
				 * packet still has to be issued before this transaction is
				 * considered complete -- the finalization that used to
				 * happen directly here (copy data, broadcast completion,
				 * bookkeeping) now happens in CA_SCT_TRANSFERRED's read
				 * branch instead, AFTER SCT's own CA phase, not before it. */
				targetChip->EndDataOutXfer(dieBKE->ActiveCommand);
				/* Copy out of ActiveTransfer into the dedicated
				 * PendingSCTTransfer field, THEN clear ActiveTransfer --
				 * TerminateDQBurst below frees the DQ bus, after which a
				 * DIFFERENT transaction (same die) may legally start its
				 * own data-out burst and would otherwise overwrite
				 * ActiveTransfer before this transaction's own SCT phase
				 * (which still needs to know which transaction it's
				 * finalizing) gets to run. */
				dieBKE->PendingSCTTransfer = dieBKE->ActiveTransfer;
				dieBKE->ActiveTransfer = nullptr;
				targetChannel->ScaArbiter->TerminateDQBurst(targetChip->ChipID, die_id);
				targetChannel->ScaArbiter->SetOutstandingDQCommand(targetChip->ChipID, die_id, false);
				startSCTSCA(targetChannel, targetChip, dieBKE);
				break;
			}
			case SCA_SimEventType::CA_SCE_TRANSFERRED:
			{
				/* M1.4b.  The mandatory SCE packet has completed on the CA
				 * bus. Branch by command code: read continues to the
				 * DQ-bus-gated data-out burst for the specific transaction
				 * PendingColumnChangeTransfer names; every program variant
				 * (SIMPLE program only -- copyback never reaches SCE)
				 * continues to the DQ-bus-gated data-in burst for the
				 * whole bundled command. */
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				switch (dieBKE->ActiveCommand->CommandCode) {
					case CMD_READ_PAGE:
					case CMD_READ_PAGE_MULTIPLANE:
						transferReadDataFromChipSCA(targetChannel, chipBKE, dieBKE, dieBKE->PendingColumnChangeTransfer);
						break;
					default:
						startDataInBurstSCA(targetChannel, targetChip, dieBKE);
						break;
				}
				break;
			}
			case SCA_SimEventType::CA_SCT_TRANSFERRED:
			{
				/* M1.4b.  The mandatory SCT packet has completed on the CA
				 * bus. Branch by command code: every program variant
				 * continues to the 10h confirm phase (startProgramConfirmSCA,
				 * unchanged from M1.4a); read finalizes the transaction HERE
				 * -- the copy/broadcast/bookkeeping tail that used to run
				 * directly inside DQ_DATA_OUT_TRANSFERRED, now moved to run
				 * strictly after SCT's own CA phase rather than before it. */
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				switch (dieBKE->ActiveCommand->CommandCode) {
					case CMD_READ_PAGE:
					case CMD_READ_PAGE_MULTIPLANE:
					{
						NVMTransactionFlash* finishedTr = dieBKE->PendingSCTTransfer;
						copy_read_data_to_transaction((NVMTransactionFlashRD*)finishedTr, dieBKE->ActiveCommand);
						broadcastTransactionServicedSignal(finishedTr);

						for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
							it != dieBKE->ActiveTransactions.end(); it++) {
							if ((*it) == finishedTr) {
								dieBKE->ActiveTransactions.erase(it);
								break;
							}
						}
						dieBKE->PendingSCTTransfer = nullptr;
						if (dieBKE->ActiveTransactions.size() == 0) {
							dieBKE->ClearCommand();
						}

						chipBKE->WaitingReadTXCount--;
						if (chipBKE->No_of_active_dies == 0) {
							if (chipBKE->WaitingReadTXCount == 0) {
								chipBKE->Status = ChipStatus::IDLE;
							} else {
								chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;
							}
						}
						if (chipBKE->Status == ChipStatus::IDLE) {
							if (dieBKE->Suspended) {
								sendResumeCommandToChip(targetChip, chipBKE);
							}
						}
						break;
					}
					default:
						startProgramConfirmSCA(targetChannel, targetChip, dieBKE);
						break;
				}
				break;
			}
			case SCA_SimEventType::CA_PROGRAM_CONFIRM_TRANSFERRED:
			{
				/* M1.4a.  The mandatory 10h confirm has just completed on
				 * the CA bus (Table 5-1/6-2 Note 2). THIS is the one and
				 * only point where FlashChip::startCommandExecution runs
				 * for a program or copyback-write command -- never at the
				 * CA-phase (12h) event, never at SCT -- so tPROG begins
				 * strictly after the full required sequence, matching
				 * both Conventional's own PROGRAM_COPYBACK_CMD_ADDR_
				 * TRANSFERRED call site shape (EndCMDDataInXfer, not
				 * EndCMDXfer) and the "exactly once" invariant. */
				targetChannel->ScaArbiter->ReleaseCABus(Simulator->Time());
				targetChip->EndCMDDataInXfer(dieBKE->ActiveCommand);
				chipBKE->No_of_active_dies++;
				chipBKE->Status = ChipStatus::WRITING;
				dieBKE->Expected_finish_time = Simulator->Time() + targetChip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time) {
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
				}
				for (auto tr : dieBKE->ActiveTransactions) {
					tr->statExecutionTime = dieBKE->Expected_finish_time - Simulator->Time();
				}
				break;
			}
			default:
				PRINT_ERROR("Unknown SCA simulation event specified for NVMPHYONFINVDDR2!")
		}

		drainSCAChannelTail(targetChannel, channel_id);
	}

	void NVMPHYONFINVDDR2::drainSCAChannelTail(ONFIChannelBase* targetChannel, flash_channel_ID_type channel_id)
	{
		/* Drain cascade. Reuses the SAME waiting-queue objects as the
		 * Conventional path (plus WaitingDataInSCA/WaitingColumnChangeSCA/
		 * WaitingProgramConfirmSCA, all SCA-only), but checks the resource
		 * each queue actually needs -- CA bus for copyback-write starts,
		 * program-confirms and column-changes; DQ bus for everything that
		 * moves data -- since the two are independent resources. Called
		 * from the tail of every SCA event handler (including
		 * CA_READ_COLUMN_CHANGE_TRANSFERRED's own early-return branch,
		 * above), so a resource release anywhere always re-attempts every
		 * waiter that resource could now satisfy. M1.4a: factored out of
		 * executeSimulatorEventSCA unchanged in its original (Stage B)
		 * portion; only the two new CA-bus waiter checks are additions. */
		if (targetChannel->ScaArbiter->GetCABusStatus() == SCACABusStatus::IDLE) {
			if (WaitingSCESCA[channel_id].size() > 0) {
				DieBookKeepingEntry* waitingBKE = WaitingSCESCA[channel_id].front();
				WaitingSCESCA[channel_id].pop_front();
				NVM::FlashMemory::FlashChip* waitChip = targetChannel->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
				startSCESCA(targetChannel, waitChip, waitingBKE);
				return;
			}
			if (WaitingSCTSCA[channel_id].size() > 0) {
				DieBookKeepingEntry* waitingBKE = WaitingSCTSCA[channel_id].front();
				WaitingSCTSCA[channel_id].pop_front();
				NVM::FlashMemory::FlashChip* waitChip = targetChannel->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
				startSCTSCA(targetChannel, waitChip, waitingBKE);
				return;
			}
			if (WaitingProgramConfirmSCA[channel_id].size() > 0) {
				DieBookKeepingEntry* waitingBKE = WaitingProgramConfirmSCA[channel_id].front();
				WaitingProgramConfirmSCA[channel_id].pop_front();
				NVM::FlashMemory::FlashChip* waitChip = targetChannel->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
				startProgramConfirmSCA(targetChannel, waitChip, waitingBKE);
				return;
			}
			if (WaitingColumnChangeSCA[channel_id].size() > 0) {
				NVMTransactionFlash* waitingTR = WaitingColumnChangeSCA[channel_id].front();
				WaitingColumnChangeSCA[channel_id].pop_front();
				ChipBookKeepingEntry* waitChipBKE = &bookKeepingTable[channel_id][waitingTR->address.ChipID];
				DieBookKeepingEntry* waitDieBKE = &(waitChipBKE->Die_book_keeping_records[waitingTR->address.DieID]);
				startReadColumnChangeSCA(targetChannel, waitChipBKE, waitDieBKE, waitingTR);
				return;
			}
			if (WaitingCopybackWrites[channel_id].size() > 0) {
				DieBookKeepingEntry* waitingBKE = WaitingCopybackWrites[channel_id].front();
				NVM::FlashMemory::FlashChip* waitChip = channels[channel_id]->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
				ChipBookKeepingEntry* waitChipBKE = &bookKeepingTable[channel_id][waitChip->ChipID];
				if (waitingBKE->ActiveTransactions.size() > 1) {
					device_stats_.IssuedMultiplaneCopybackProgramCMD++;
					waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
				} else {
					device_stats_.IssuedCopybackProgramCMD++;
					waitingBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
				}
				const sim_time_type ca_time = targetChannel->ScaTiming->ProgramCANDTime[waitingBKE->ActiveTransactions.size()];
				waitChip->StartCMDXfer();
				waitChipBKE->Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + ca_time, this, waitingBKE, (int)SCA_SimEventType::CA_PROGRAM_CMD_ADDR_TRANSFERRED);
				waitChipBKE->OngoingDieCMDTransfers.push(waitingBKE);

				waitingBKE->Expected_finish_time = Simulator->Time() + ca_time
					+ waitChip->GetCommandExecutionLatencyForMode(waitingBKE->ActiveCommand->CommandCode, waitingBKE->ActiveCommand->Address[0].PageID, waitingBKE->ActiveCommand->Mode);
				if (waitChipBKE->Expected_command_exec_finish_time < waitingBKE->Expected_finish_time) {
					waitChipBKE->Expected_command_exec_finish_time = waitingBKE->Expected_finish_time;
				}

				WaitingCopybackWrites[channel_id].pop_front();
				targetChannel->ScaArbiter->AcquireCABus(waitChip->ChipID, waitingBKE->ActiveTransactions.front()->address.DieID);
				return;
			}
		}

		if (targetChannel->ScaArbiter->GetDQBusStatus() == SCADQBurstStatus::IDLE) {
			if (WaitingDataInSCA[channel_id].size() > 0) {
				DieBookKeepingEntry* waitingBKE = WaitingDataInSCA[channel_id].front();
				WaitingDataInSCA[channel_id].pop_front();
				NVM::FlashMemory::FlashChip* waitChip = targetChannel->Chips[waitingBKE->ActiveTransactions.front()->address.ChipID];
				startDataInBurstSCA(targetChannel, waitChip, waitingBKE);
				return;
			}
			if (WaitingMappingRead_TX[channel_id].size() > 0) {
				NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingMappingRead_TX[channel_id].front();
				WaitingMappingRead_TX[channel_id].PopFront();
				transferReadDataFromChipSCA(targetChannel, &bookKeepingTable[channel_id][waitingTR->address.ChipID],
					&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);
				return;
			}
			if (WaitingReadTX[channel_id].size() > 0) {
				NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingReadTX[channel_id].front();
				WaitingReadTX[channel_id].PopFront();
				transferReadDataFromChipSCA(targetChannel, &bookKeepingTable[channel_id][waitingTR->address.ChipID],
					&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);
				return;
			}
			if (WaitingGCRead_TX[channel_id].size() > 0) {
				NVMTransactionFlashRD* waitingTR = (NVMTransactionFlashRD*)WaitingGCRead_TX[channel_id].front();
				WaitingGCRead_TX[channel_id].PopFront();
				transferReadDataFromChipSCA(targetChannel, &bookKeepingTable[channel_id][waitingTR->address.ChipID],
					&(bookKeepingTable[channel_id][waitingTR->address.ChipID].Die_book_keeping_records[waitingTR->address.DieID]), waitingTR);
				return;
			}
		}

		if (targetChannel->ScaArbiter->GetCABusStatus() == SCACABusStatus::IDLE) {
			broadcastChannelIdleSignal(channel_id);
		}
	}

	void NVMPHYONFINVDDR2::handleReadySignalFromChipSCA(NVMPHYONFINVDDR2* self, NVM::FlashMemory::FlashChip* chip, NVM::FlashMemory::Flash_Command* command)
	{
		ChipBookKeepingEntry* chipBKE = &self->bookKeepingTable[chip->ChannelID][chip->ChipID];
		DieBookKeepingEntry* dieBKE = &(chipBKE->Die_book_keeping_records[command->Address[0].DieID]);
		ONFIChannelBase* channel = self->channels[chip->ChannelID];

		switch (command->CommandCode)
		{
		case CMD_READ_PAGE:
		case CMD_READ_PAGE_MULTIPLANE:
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)
				chipBKE->Status = ChipStatus::WAIT_FOR_DATA_OUT;

			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
			{
				chipBKE->WaitingReadTXCount++;
				/* M1.4a.  Array read (tR) has just completed for this
				 * transaction. ONFI 6.0 Sec 5.9.6 requires a Change Read
				 * Column Enhanced CA packet before the SCE that starts its
				 * data-out burst -- gated on the CA bus, not the DQ bus;
				 * transferReadDataFromChipSCA (DQ-bus-gated) is reached
				 * only once that CA phase itself completes
				 * (CA_READ_COLUMN_CHANGE_TRANSFERRED, below). */
				if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::IDLE)
					self->startReadColumnChangeSCA(channel, chipBKE, dieBKE, (*it));
				else
					self->WaitingColumnChangeSCA[chip->ChannelID].push_back((*it));
			}
			break;
		case CMD_READ_PAGE_COPYBACK:
		case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0)
				chipBKE->Status = ChipStatus::WAIT_FOR_COPYBACK_CMD;
			if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::IDLE)
			{
				if (dieBKE->ActiveTransactions.size() > 1)
				{
					self->device_stats_.IssuedMultiplaneCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE;
				}
				else
				{
					self->device_stats_.IssuedCopybackProgramCMD++;
					dieBKE->ActiveCommand->CommandCode = CMD_PROGRAM_PAGE_COPYBACK;
				}

				const sim_time_type ca_time = channel->ScaTiming->ProgramCANDTime[dieBKE->ActiveTransactions.size()];
				for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
					it != dieBKE->ActiveTransactions.end(); it++)
				{
					(*it)->statTransferTime += ca_time;
				}
				chip->StartCMDXfer();
				chipBKE->Status = ChipStatus::CMD_IN;
				Simulator->RegisterSimEvent(Simulator->Time() + ca_time,
					self, dieBKE, (int)SCA_SimEventType::CA_PROGRAM_CMD_ADDR_TRANSFERRED);
				chipBKE->OngoingDieCMDTransfers.push(dieBKE);
				channel->ScaArbiter->AcquireCABus(chip->ChipID, command->Address[0].DieID);

				dieBKE->Expected_finish_time = Simulator->Time() + ca_time
					+ chip->GetCommandExecutionLatencyForMode(dieBKE->ActiveCommand->CommandCode, dieBKE->ActiveCommand->Address[0].PageID, dieBKE->ActiveCommand->Mode);
				if (chipBKE->Expected_command_exec_finish_time < dieBKE->Expected_finish_time)
					chipBKE->Expected_command_exec_finish_time = dieBKE->Expected_finish_time;
			}
			else self->WaitingCopybackWrites[chip->ChannelID].push_back(dieBKE);
			break;
		case CMD_PROGRAM_PAGE:
		case CMD_PROGRAM_PAGE_MULTIPLANE:
		case CMD_PROGRAM_PAGE_ONE_SHOT:
		case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
		case CMD_PROGRAM_PAGE_COPYBACK:
		case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
		{
			int i = 0;
			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++, i++)
			{
				((NVMTransactionFlashWR*)(*it))->Content = command->Meta_data[i].LPA;
				self->broadcastTransactionServicedSignal(*it);
			}
			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					self->sendResumeCommandToChip(chip, chipBKE);
			break;
		}
		case CMD_ERASE_BLOCK:
		case CMD_ERASE_BLOCK_MULTIPLANE:
			for (std::list<NVMTransactionFlash*>::iterator it = dieBKE->ActiveTransactions.begin();
				it != dieBKE->ActiveTransactions.end(); it++)
				self->broadcastTransactionServicedSignal(*it);
			dieBKE->ActiveTransactions.clear();
			dieBKE->ClearCommand();

			chipBKE->No_of_active_dies--;
			if (chipBKE->No_of_active_dies == 0 && chipBKE->WaitingReadTXCount == 0)
				chipBKE->Status = ChipStatus::IDLE;
			if (chipBKE->Status == ChipStatus::IDLE)
				if (chipBKE->HasSuspend)
					self->sendResumeCommandToChip(chip, chipBKE);
			break;
		default:
			break;
		}

		if (channel->ScaArbiter->GetCABusStatus() == SCACABusStatus::IDLE)
			self->broadcastChannelIdleSignal(chip->ChannelID);
		else if (chipBKE->Status == ChipStatus::IDLE)
			self->broadcastChipIdleSignal(chip);
	}
}
