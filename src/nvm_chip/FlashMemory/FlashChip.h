#ifndef FLASHCHIP_H
#define FLASHCHIP_H

#include "../../sim/Sim_Defs.h"
#include "../../sim/SimEvent.h"
#include "../../sim/Engine.h"
#include "../../sim/SimReporter.h"
#include "../NVMChip.h"
#include "FlashTypes.h"
#include "Die.h"
#include "Flash_Command.h"
#include <vector>
#include <stdexcept>

namespace NVM
{
	namespace FlashMemory
	{
		class FlashChip : public NVMChip
		{
			enum class Internal_Status { IDLE, BUSY };
			enum class Chip_Sim_Event_Type { COMMAND_FINISHED };
		public:
			FlashChip(const sim_object_id_type&,
				flash_channel_ID_type channelID,
				flash_chip_ID_type localChipID,
				Flash_Technology_Type flash_technology, 
				unsigned int dieNo,
				unsigned int PlaneNoPerDie,
				unsigned int Block_no_per_plane,
				unsigned int Page_no_per_block,
				sim_time_type *readLatency,
				sim_time_type oneShotProgramLatency,
				sim_time_type *programLatency,
				sim_time_type eraseLatency,
				sim_time_type suspendProgramLatency,
				sim_time_type suspendEraseLatency,
				sim_time_type commProtocolDelayRead = 20,
				sim_time_type commProtocolDelayWrite = 0,
				sim_time_type commProtocolDelayErase = 0,
				// M2.2 Checkpoint 1.  Mandatory, explicit pSLC latencies
				// (D5 -- never derived from the native arrays above).
				// Trailing defaults of 0 preserve every existing call
				// site's behavior unchanged; these are only ever
				// non-zero, and only ever read, when the device's own
				// pSLC_Enabled=true (StorageSubsystemBuilder.cpp wires
				// the real configured values through in that case).
				sim_time_type pslcReadLatency = 0,
				sim_time_type pslcProgramLatency = 0,
				sim_time_type pslcEraseLatency = 0);
			~FlashChip() override;
			flash_channel_ID_type ChannelID;
			flash_chip_ID_type ChipID;         //Flashchip position in its related channel

			void StartCMDXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void StartCMDDataInXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void StartDataOutXfer()
			{
				this->lastTransferStart = Simulator->Time();
			}
			void EndCMDXfer(Flash_Command* command)//End transferring write data to the Flash chip
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				startCommandExecution(command);

				this->lastTransferStart = INVALID_TIME;
			}
			void EndCMDDataInXfer(Flash_Command* command)//End transferring write data of a group of multi-plane transactions to the Flash chip
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				startCommandExecution(command);

				this->lastTransferStart = INVALID_TIME;
			}
			void EndDataOutXfer(Flash_Command* command)
			{
				this->STAT_totalXferTime += (Simulator->Time() - this->lastTransferStart);
				if (this->idleDieNo != die_no)
					STAT_totalOverlappedXferExecTime += (Simulator->Time() - lastTransferStart);
				this->Dies[command->Address[0].DieID]->STAT_TotalXferTime += (Simulator->Time() - lastTransferStart);

				this->lastTransferStart = INVALID_TIME;
			}
			void ChangeMemoryStatusPreconditioning(const NVMMemoryAddress* address, const void* status_info) override;
			// Reads back what ChangeMemoryStatusPreconditioning wrote, so the
			// preconditioned state can be audited against the mapping table.  There is
			// no simulated latency here and no event: like its counterpart it is only
			// legal before the simulation starts.
			void ReadMemoryStatusPreconditioning(const NVMMemoryAddress* address, void* status_info) const;
			void StartSimulation() override;
			void ValidateSimulationConfig() override;
			void SetupTriggers() override;
			void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
			// Registered with the controller instance that owns this chip, and
			// invoked with it; see the note on NVMPHYONFI's signals.
			typedef void(*ChipReadySignalHandlerType) (void* context, FlashChip* targetChip, Flash_Command* command);
			void ConnectToChipReadySignal(ChipReadySignalHandlerType, void* context);
			
			sim_time_type GetCommandExecutionLatency(command_code_type CMDCode, flash_page_ID_type pageID)
			{
				int latencyType = 0;
                switch(flash_technology)
                {
                    case Flash_Technology_Type::SLC:
                        // SLC stores one bit per cell -- exactly one latency type
                        // regardless of pageID, matching latencyType's own
                        // pre-switch initial value (0) exactly; this case changes
                        // no behavior, it only makes the switch exhaustive.
                        latencyType = 0;
                        break;
                    case Flash_Technology_Type::MLC:
                        latencyType = pageID % 2;
                        break;
                    case Flash_Technology_Type::TLC:
                        latencyType =  pageID % 3;
                        break;
                    case Flash_Technology_Type::QLC:
                        latencyType = pageID % 4;
                        break;
                }

				switch (CMDCode)
				{
					case CMD_READ_PAGE:
					case CMD_READ_PAGE_MULTIPLANE:
					case CMD_READ_PAGE_COPYBACK:
					case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
						return _readLatency[latencyType] + _RBSignalDelayRead;
					case CMD_PROGRAM_PAGE:
					case CMD_PROGRAM_PAGE_MULTIPLANE:
					case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
					case CMD_PROGRAM_PAGE_ONE_SHOT:
					case CMD_PROGRAM_PAGE_COPYBACK:
					case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
						if (CMDCode == CMD_PROGRAM_PAGE_ONE_SHOT || CMDCode == CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE) {
								return _oneShotProgramLatency + _RBSignalDelayWrite;
						}
						return _programLatency[latencyType] + _RBSignalDelayWrite;
					case CMD_ERASE_BLOCK:
					case CMD_ERASE_BLOCK_MULTIPLANE:
						return _eraseLatency + _RBSignalDelayErase;
					default:
						throw std::invalid_argument("Unsupported command for flash chip.");
				}
			}

			/* M2.2 Checkpoint 1.  Mode-aware overload establishing the latency-
			 * selection mechanism docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §2.5
			 * requires, WITHOUT wiring any live dispatch path to call it with
			 * mode=PSLC yet (no allocation path places a block in PSLC mode
			 * before a later checkpoint -- see FlashBlockManagerBase.h's
			 * BlockPoolSlotType::Mode comment). For mode=NATIVE this delegates
			 * to the existing, unmodified function above -- byte-identical,
			 * same array, same RB signal delays, same technology switch.
			 * For mode=PSLC it NEVER reads the native per-bit-level array
			 * (D5 -- the mistake this design must not make, per the
			 * implementation contract's §2.6): the three mandatory latencies
			 * are plain scalars, since pSLC always writes exactly one
			 * bit-plane and has no per-bit-level variation to select among. */
			sim_time_type GetCommandExecutionLatencyForMode(command_code_type CMDCode, flash_page_ID_type pageID, BlockDensityMode mode)
			{
				if (mode == BlockDensityMode::NATIVE) {
					return GetCommandExecutionLatency(CMDCode, pageID);
				}

				switch (CMDCode)
				{
					case CMD_READ_PAGE:
					case CMD_READ_PAGE_MULTIPLANE:
					case CMD_READ_PAGE_COPYBACK:
					case CMD_READ_PAGE_COPYBACK_MULTIPLANE:
						return _pslcReadLatency + _RBSignalDelayRead;
					case CMD_PROGRAM_PAGE:
					case CMD_PROGRAM_PAGE_MULTIPLANE:
					case CMD_PROGRAM_PAGE_ONE_SHOT_MULTIPLANE:
					case CMD_PROGRAM_PAGE_ONE_SHOT:
					case CMD_PROGRAM_PAGE_COPYBACK:
					case CMD_PROGRAM_PAGE_COPYBACK_MULTIPLANE:
						return _pslcProgramLatency + _RBSignalDelayWrite;
					case CMD_ERASE_BLOCK:
					case CMD_ERASE_BLOCK_MULTIPLANE:
						return _pslcEraseLatency + _RBSignalDelayErase;
					default:
						throw std::invalid_argument("Unsupported command for flash chip.");
				}
			}

			bool IsDieSuspendable(flash_die_ID_type dieID) const;
			void Suspend(flash_die_ID_type dieID);
			void Resume(flash_die_ID_type dieID);
			sim_time_type GetSuspendProgramTime();
			sim_time_type GetSuspendEraseTime();
			void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter);
			LPA_type GetMetadata(flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id);//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		private:
			Flash_Technology_Type flash_technology;
			Internal_Status status;
			unsigned int idleDieNo;
			Die** Dies;
			unsigned int die_no;
			/* plane_no_in_die/block_no_in_plane confirmed write-only --
			 * every bare use inside the constructor's own body refers to the
			 * constructor parameters of the same names (which shadow these
			 * members there); no other method reads either. */
			unsigned int page_no_per_block;                 //indicate how many pages in a block
			sim_time_type *_readLatency, *_programLatency, _eraseLatency;
			sim_time_type _oneShotProgramLatency;
			sim_time_type _suspendProgramLatency, _suspendEraseLatency;
			sim_time_type _RBSignalDelayRead, _RBSignalDelayWrite, _RBSignalDelayErase;
			// M2.2 Checkpoint 1.  See the constructor's trailing pslc* parameters;
			// zero (and never read via GetCommandExecutionLatencyForMode) unless
			// pSLC_Enabled=true.
			sim_time_type _pslcReadLatency, _pslcProgramLatency, _pslcEraseLatency;
			sim_time_type lastTransferStart;
			sim_time_type executionStartTime, expectedFinishTime;

			unsigned long STAT_readCount, STAT_progamCount, STAT_eraseCount;
			unsigned long STAT_totalSuspensionCount, STAT_totalResumeCount;
			sim_time_type STAT_totalExecTime, STAT_totalXferTime, STAT_totalOverlappedXferExecTime;

			void startCommandExecution(Flash_Command* command);
			void finishCommandExecution(Flash_Command* command);
			void broadcastReadySignal(Flash_Command* command);
			std::vector<std::pair<void*, ChipReadySignalHandlerType> > connectedReadyHandlers;
		};
	}
}

#endif // !FLASHCHIP_H
