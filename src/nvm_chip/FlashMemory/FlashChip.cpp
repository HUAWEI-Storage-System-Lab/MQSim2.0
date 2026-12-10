#include "../../sim/Sim_Defs.h"
#include "../../sim/Engine.h"
#include "FlashChip.h"


namespace NVM
{
	namespace FlashMemory
	{
		FlashChip::FlashChip(const sim_object_id_type& id,
			flash_channel_ID_type channelID,
			flash_chip_ID_type localChipID,
			Flash_Technology_Type flash_technology, 
			unsigned int dieNo,
			unsigned int PlaneNoPerDie,
			unsigned int Block_no_per_plane,
			unsigned int Page_no_per_block,
			sim_time_type* readLatency,
			sim_time_type oneShotProgramLatency,
			sim_time_type* programLatency,
			sim_time_type eraseLatency,
			sim_time_type suspendProgramLatency,
			sim_time_type suspendEraseLatency,
			sim_time_type commProtocolDelayRead,
			sim_time_type commProtocolDelayWrite,
			sim_time_type commProtocolDelayErase,
			sim_time_type pslcReadLatency,
			sim_time_type pslcProgramLatency,
			sim_time_type pslcEraseLatency)
			: NVMChip(id), ChannelID(channelID), ChipID(localChipID), flash_technology(flash_technology),
			status(Internal_Status::IDLE), die_no(dieNo), page_no_per_block(Page_no_per_block),
			_RBSignalDelayRead(commProtocolDelayRead), _RBSignalDelayWrite(commProtocolDelayWrite), _RBSignalDelayErase(commProtocolDelayErase),
			_pslcReadLatency(pslcReadLatency), _pslcProgramLatency(pslcProgramLatency), _pslcEraseLatency(pslcEraseLatency),
			lastTransferStart(INVALID_TIME), executionStartTime(INVALID_TIME), expectedFinishTime(INVALID_TIME),
			STAT_readCount(0), STAT_progamCount(0), STAT_eraseCount(0),
			STAT_totalSuspensionCount(0), STAT_totalResumeCount(0),
			STAT_totalExecTime(0), STAT_totalXferTime(0), STAT_totalOverlappedXferExecTime(0)
		{
			int bits_per_cell = static_cast<int>(flash_technology);
			_readLatency = new sim_time_type[bits_per_cell];
			_programLatency = new sim_time_type[bits_per_cell];
			_oneShotProgramLatency = oneShotProgramLatency;
			for (int i = 0; i < bits_per_cell; i++) {
				_readLatency[i] = readLatency[i];
				_programLatency[i] = programLatency[i];
			}
			_eraseLatency = eraseLatency;
			_suspendProgramLatency = suspendProgramLatency;
			_suspendEraseLatency = suspendEraseLatency;
			idleDieNo = dieNo;
			Dies = new Die*[dieNo];
			for (unsigned int dieID = 0; dieID < dieNo; dieID++) {
				Dies[dieID] = new Die(PlaneNoPerDie, Block_no_per_plane, Page_no_per_block);
			}
		}

		FlashChip::~FlashChip()
		{
			for (unsigned int dieID = 0; dieID < die_no; dieID++) {
				delete Dies[dieID];
			}
			delete[] Dies;
			delete[] _readLatency;
			delete[] _programLatency;
		}

		void FlashChip::ConnectToChipReadySignal(ChipReadySignalHandlerType function, void* context)
		{
			connectedReadyHandlers.push_back(std::make_pair(context, function));
		}
		
		void FlashChip::StartSimulation()
		{
		}

		void FlashChip::ValidateSimulationConfig()
		{
			if (Dies == nullptr || die_no == 0) {
				PRINT_ERROR("Flash chip " << ID() << ": has no dies!")
			}

			for (unsigned int i = 0; i < die_no; i++) {
				if (Dies[i]->Planes == nullptr) {
					PRINT_ERROR("Flash chip" << ID() << ": die (" + ID() + ") has no planes!")
				}
			}
		}
		
		void FlashChip::ChangeMemoryStatusPreconditioning(const NVMMemoryAddress* address, const void* status_info)
		{
			PhysicalPageAddress* flash_address = (PhysicalPageAddress*)address;
			Dies[flash_address->DieID]->Planes[flash_address->PlaneID]->Blocks[flash_address->BlockID]->Pages[flash_address->PageID].Metadata.LPA = *(LPA_type*)status_info;
		}

		void FlashChip::ReadMemoryStatusPreconditioning(const NVMMemoryAddress* address, void* status_info) const
		{
			const PhysicalPageAddress* flash_address = (const PhysicalPageAddress*)address;
			*(LPA_type*)status_info = Dies[flash_address->DieID]->Planes[flash_address->PlaneID]->Blocks[flash_address->BlockID]->Pages[flash_address->PageID].Metadata.LPA;
		}
		
		void FlashChip::SetupTriggers()
		{
			MQSimEngine::SimObject::SetupTriggers();
		}
		
		void FlashChip::ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev)
		{
			Chip_Sim_Event_Type eventType = (Chip_Sim_Event_Type)ev->Type;
			Flash_Command* command = (Flash_Command*)ev->Parameters;

			switch (eventType) {
				case Chip_Sim_Event_Type::COMMAND_FINISHED:
					finishCommandExecution(command);
					break;
			}
		}

		LPA_type FlashChip::GetMetadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id)//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid.
		{
			return Dies[die_id]->Planes[plane_id]->Blocks[block_id]->Pages[page_id].Metadata.LPA;
		}

		void FlashChip::startCommandExecution(Flash_Command* command)
		{
			Die* targetDie = Dies[command->Address[0].DieID];

			int planeCount = 0;
			/* A signed -1 sentinel compared against the unsigned
			 * PlaneID relied on unsigned wraparound to force the first
			 * comparison to read as "different" -- well-defined, but a
			 * -Wsign-compare mismatch. An explicit "seen yet" flag (the
			 * same idiom already used elsewhere in this codebase, e.g.
			 * SCAChannelArbiter's own ca_owner_set_/dq_owner_set_) states
			 * the same intent directly instead. */
			bool haveLastPlaneId = false;
			flash_plane_ID_type lastPlaneId = 0;
			for (auto add : command->Address)
			{
				if (!haveLastPlaneId || add.PlaneID != lastPlaneId)
				{
					lastPlaneId = add.PlaneID;
					haveLastPlaneId = true;
					planeCount++;
				}
			}

			//If this is a simple command (not multiplane) then there should be only one address
			if (planeCount > 1
				&& (command->CommandCode == CMD_READ_PAGE
					|| command->CommandCode == CMD_PROGRAM_PAGE
					|| command->CommandCode == CMD_PROGRAM_PAGE_ONE_SHOT
					|| command->CommandCode == CMD_ERASE_BLOCK)) {
				PRINT_ERROR("Flash chip " << ID() << ": executing a flash operation on a busy die!")
			}

			targetDie->Expected_finish_time = Simulator->Time() + GetCommandExecutionLatencyForMode(command->CommandCode, command->Address[0].PageID, command->Mode);
			targetDie->CommandFinishEvent = Simulator->RegisterSimEvent(targetDie->Expected_finish_time,
				this, command, static_cast<int>(Chip_Sim_Event_Type::COMMAND_FINISHED));
			targetDie->CurrentCMD = command;
			targetDie->Status = DieStatus::BUSY;
			idleDieNo--;

			if (status == Internal_Status::IDLE) {
				executionStartTime = Simulator->Time();
				expectedFinishTime = targetDie->Expected_finish_time;
				status = Internal_Status::BUSY;
			}

			DEBUG("Command execution started on channel: " << this->ChannelID << " chip: " << this->ChipID)
		}

		void FlashChip::finishCommandExecution(Flash_Command* command)
		{
			Die* targetDie = Dies[command->Address[0].DieID];

			targetDie->STAT_TotalReadTime += GetCommandExecutionLatencyForMode(command->CommandCode, command->Address[0].PageID, command->Mode);
			targetDie->Expected_finish_time = INVALID_TIME;
			targetDie->CommandFinishEvent = nullptr;
			targetDie->CurrentCMD = nullptr;
			targetDie->Status = DieStatus::IDLE;
			this->idleDieNo++;
			if (idleDieNo == die_no) {
				this->status = Internal_Status::IDLE;
				STAT_totalExecTime += Simulator->Time() - executionStartTime;
				if (this->lastTransferStart != INVALID_TIME) {
					STAT_totalOverlappedXferExecTime += Simulator->Time() - lastTransferStart;
				}
			}

			switch (command->CommandCode)
			{
				case CMD_READ_PAGE:
				case CMD_READ_PAGE_MULTIPLANE:
				case CMD_READ_PAGE_COPYBACK:
				case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
					DEBUG("Channel " << this->ChannelID << " Chip " << this->ChipID << "- Finished executing read command")
					for (unsigned int planeCntr = 0; planeCntr < command->Address.size(); planeCntr++) {
						STAT_readCount++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Read_count++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Blocks[command->Address[planeCntr].BlockID]->Pages[command->Address[planeCntr].PageID].ReadMetadata(command->Meta_data[planeCntr]);
					}
					break;
				case CMD_PROGRAM_PAGE:
				case CMD_PROGRAM_PAGE_MULTIPLANE:
				case CMD_PROGRAM_PAGE_ONE_SHOT:
				case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
				case CMD_PROGRAM_PAGE_COPYBACK:
				case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
					DEBUG("Channel " << this->ChannelID << " Chip " << this->ChipID << "- Finished executing program command")
					for (unsigned int addrCntr = 0; addrCntr < command->Address.size(); addrCntr++) {
						STAT_progamCount++;
						targetDie->Planes[command->Address[addrCntr].PlaneID]->Progam_count++;
						targetDie->Planes[command->Address[addrCntr].PlaneID]->Blocks[command->Address[addrCntr].BlockID]->Pages[command->Address[addrCntr].PageID].WriteMetadata(command->Meta_data[addrCntr]);
					}
					break;
				case CMD_ERASE_BLOCK:
				case CMD_ERASE_BLOCK_MULTIPLANE:
				{
					for (unsigned int planeCntr = 0; planeCntr < command->Address.size(); planeCntr++) {
						STAT_eraseCount++;
						targetDie->Planes[command->Address[planeCntr].PlaneID]->Erase_count++;
						Block* targetBlock = targetDie->Planes[command->Address[planeCntr].PlaneID]->Blocks[command->Address[planeCntr].BlockID];
						for (unsigned int i = 0; i < page_no_per_block; i++) {
							//targetBlock->Pages[i].Metadata.SourceStreamID = NO_STREAM;
							//targetBlock->Pages[i].Metadata.Status = FREE_PAGE;
							targetBlock->Pages[i].Metadata.LPA = NO_LPA;
						}
					}
					break;
				}
				default:
					PRINT_ERROR("Flash chip " << ID() << ": unhandled flash command type!")
			}

			//In MQSim, flash chips always announce their status using the ready/busy signal; the controller does not issue a die status read command
			broadcastReadySignal(command);
		}

		void FlashChip::broadcastReadySignal(Flash_Command* command)
		{
			for (auto& binding : connectedReadyHandlers) {
				binding.second(binding.first, this, command);
			}
		}

		bool FlashChip::IsDieSuspendable(flash_die_ID_type dieID) const
		{
			Die* d = Dies[dieID];
			return d->CommandFinishEvent != nullptr && d->CurrentCMD != nullptr && !d->Suspended;
		}

		void FlashChip::Suspend(flash_die_ID_type dieID)
		{
			STAT_totalExecTime += Simulator->Time() - executionStartTime;

			Die* targetDie = Dies[dieID];
			if (targetDie->Suspended) {
				PRINT_ERROR("Flash chip" << ID() << ": suspending a previously suspended flash chip! This is illegal.")
			}
			/* Only a live command can be suspended.  finishCommandExecution clears
			 * CommandFinishEvent and CurrentCMD before it broadcasts the die as ready,
			 * so a scheduler re-entered from inside that broadcast -- which is what a
			 * garbage-collection completion does -- can still see the PHY's own
			 * bookkeeping as busy and ask to suspend a command that has already
			 * retired.  IgnoreSimEvent below would then be handed a null event.
			 *
			 * The schedulers revalidate with IsDieSuspendable immediately before
			 * calling this, so on the established path this cannot fire; it states the
			 * precondition where it is actually depended upon rather than trusting
			 * every caller to have checked. */
			if (targetDie->CommandFinishEvent == nullptr || targetDie->CurrentCMD == nullptr) {
				PRINT_ERROR("Flash chip" << ID() << ": suspending die " << dieID
					<< " whose command has already finished! There is nothing live to suspend.")
			}

			/*if (targetDie->CurrentCMD & CMD_READ != 0)
			throw "Suspend is not supported for read operations!";*/

			targetDie->RemainingSuspendedExecTime = targetDie->Expected_finish_time - Simulator->Time();
			Simulator->IgnoreSimEvent(targetDie->CommandFinishEvent);//The simulator engine should not execute the finish event for the suspended command
			targetDie->CommandFinishEvent = nullptr;

			targetDie->SuspendedCMD = targetDie->CurrentCMD;
			targetDie->CurrentCMD = nullptr;
			targetDie->Suspended = true;
			STAT_totalSuspensionCount++;

			targetDie->Status = DieStatus::IDLE;
			this->idleDieNo++;
			if (this->idleDieNo == die_no) {
				this->status = Internal_Status::IDLE;
			}

			executionStartTime = INVALID_TIME;
			expectedFinishTime = INVALID_TIME;
		}

		void FlashChip::Resume(flash_die_ID_type dieID)
		{
			Die* targetDie = Dies[dieID];
			if (!targetDie->Suspended) {
				PRINT_ERROR("Flash chip " << ID() << ": resume flash command is requested, but there is no suspended flash command!")
			}

			targetDie->CurrentCMD = targetDie->SuspendedCMD;
			targetDie->SuspendedCMD = nullptr;
			targetDie->Suspended = false;
			STAT_totalResumeCount++;

			targetDie->Expected_finish_time = Simulator->Time() + targetDie->RemainingSuspendedExecTime;
			targetDie->CommandFinishEvent = Simulator->RegisterSimEvent(targetDie->Expected_finish_time,
				this, targetDie->CurrentCMD, static_cast<int>(Chip_Sim_Event_Type::COMMAND_FINISHED));
			if (targetDie->Expected_finish_time > this->expectedFinishTime) {
				this->expectedFinishTime = targetDie->Expected_finish_time;
			}

			targetDie->Status = DieStatus::BUSY;
			this->idleDieNo--;
			this->status = Internal_Status::BUSY;
			executionStartTime = Simulator->Time();
		}

		sim_time_type FlashChip::GetSuspendProgramTime()
		{
			return _suspendProgramLatency;
		}
	
		sim_time_type FlashChip::GetSuspendEraseTime()
		{
			return _suspendEraseLatency;
		}

		void FlashChip::ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter)
		{
			std::string tmp = name_prefix;
			xmlwriter.WriteStartElementTag(tmp + ".FlashChips");

			std::string attr = "ID";
			std::string val = "@" + std::to_string(ChannelID) + "@" + std::to_string(ChipID);
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Fraction_of_Time_in_Execution";
			val = std::to_string(STAT_totalExecTime / double(Simulator->Time()));
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Fraction_of_Time_in_DataXfer";
			val = std::to_string(STAT_totalXferTime / double(Simulator->Time()));
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Fraction_of_Time_in_DataXfer_and_Execution";
			val = std::to_string(STAT_totalOverlappedXferExecTime / double(Simulator->Time()));
			xmlwriter.WriteAttributeStringInline(attr, val);

			attr = "Fraction_of_Time_Idle";
			val = std::to_string((Simulator->Time() - STAT_totalOverlappedXferExecTime - STAT_totalXferTime) / double(Simulator->Time()));
			xmlwriter.WriteAttributeStringInline(attr, val);
		
			xmlwriter.WriteEndElementTag();
		}
	}
}
