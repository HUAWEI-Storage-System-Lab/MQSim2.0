#ifndef TSUPRIORITYOUTOFORDER_H_
#define TSUPRIORITYOUTOFORDER_H_

#include <list>
#include "TSUBase.h"
#include "NVMTransactionFlash.h"
#include "NVMPHYONFINVDDR2.h"
#include "FTL.h"

namespace SSD_Components
{
class FTL;

/*
	* This class implements a transaction scheduling unit which supports:
	* 1. Out-of-order execution of flash transactions, similar to the Sprinkler proposal
	*    described in "Jung et al., Sprinkler: Maximizing resource utilization in many-chip
	*    solid state disks, HPCA, 2014".
	* 2. Program and erase suspension, similar to the proposal described in "G. Wu and X. He,
	*    Reducing SSD read latency via NAND flash program and erase suspension, FAST 2012".
	*/
class TSUPriorityOutOfOrder : public TSUBase
{
public:
    TSUPriorityOutOfOrder(const sim_object_id_type &id,
        FTL *ftl,
        NVMPHYONFINVDDR2 *NVMController,
        Flash_Technology_Type flashTechnology,
        unsigned int Channel_no,
        unsigned int chipsPerChannel,
        unsigned int DieNoPerChip,
        unsigned int PlaneNoPerDie,
        sim_time_type WriteReasonableSuspensionTimeForRead,
        sim_time_type EraseReasonableSuspensionTimeForRead,
        sim_time_type EraseReasonableSuspensionTimeForWrite,
        bool eraseSuspensionEnabled,
        bool programSuspensionEnabled,
        bool oneShotProgrammingEnabled);
    ~TSUPriorityOutOfOrder();
    
    void Schedule() override;
    unsigned int GetTotalUserQueueDepthInSectors() const override;
    bool HasOutstandingTransactions() const override;

    void StartSimulation() override;
    void ValidateSimulationConfig() override;
    void ExecuteSimulatorEvent(MQSimEngine::SimEvent *) override;
    void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter) override;

private:
    Flash_Transaction_Queue ***UserReadTRQueue;
    Flash_Transaction_Queue ***UserWriteTRQueue;
    Flash_Transaction_Queue **GCReadTRQueue;
    Flash_Transaction_Queue **GCWriteTRQueue;
    Flash_Transaction_Queue **GCEraseTRQueue;
    Flash_Transaction_Queue **MappingReadTRQueue;
    Flash_Transaction_Queue **MappingWriteTRQueue;
    IOFlowPriorityClass::Priority **nextPriorityClassRead;
    IOFlowPriorityClass::Priority **nextPriorityClassWrite;
    int **currentWeightRead;
    int **currentWeightWrite;

    bool serviceReadTransaction(NVM::FlashMemory::FlashChip *chip) override;
    bool serviceWriteTransaction(NVM::FlashMemory::FlashChip *chip) override;
    bool serviceEraseTransaction(NVM::FlashMemory::FlashChip *chip) override;
    Flash_Transaction_Queue *getNextReadServiceQueue(NVM::FlashMemory::FlashChip *chip);
    Flash_Transaction_Queue *getNextWriteServiceQueue(NVM::FlashMemory::FlashChip *chip);
};
} // namespace SSD_Components

#endif // TSUPRIORITYOUTOFORDER_H_