#ifndef NVMPHYONFINVDDR2_H
#define NVMPHYONFINVDDR2_H

#include <queue>
#include <list>
#include "../sim/Sim_Defs.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/FlashMemory/Flash_Command.h"
#include "NVMPHYONFI.h"
#include "Stats.h"
#include "ONFIChannelBase.h"
#include "Flash_Transaction_Queue.h"
#include "NVMPHYBookKeeping.h"

namespace SSD_Components
{
	enum class NVDDR2_SimEventType
	{
		READ_DATA_TRANSFERRED, READ_CMD_ADDR_TRANSFERRED,
		PROGRAM_CMD_ADDR_DATA_TRANSFERRED,
		PROGRAM_COPYBACK_CMD_ADDR_TRANSFERRED,
		ERASE_SETUP_COMPLETED
	};

	/* M1.3.  SCA's CA-phase and DQ-phase are separate events so that the CA
	 * bus and DQ bus are never forced to stay occupied together the way
	 * Conventional's single PROGRAM_CMD_ADDR_DATA_TRANSFERRED event holds
	 * the one combined resource busy for command+address+data-in as a
	 * single span (see NVMPHYONFINVDDR2.cpp's SCA dispatch functions for
	 * the full event-by-event reasoning). Dispatched only for events on a
	 * channel whose ScaArbiter is non-null, so there is no numbering
	 * collision with NVDDR2_SimEventType -- ExecuteSimulatorEvent decides
	 * which enum applies by checking the event's own channel, before
	 * interpreting ev->Type as either one. */
	enum class SCA_SimEventType
	{
		CA_CMD_ADDR_TRANSFERRED,          // read, copyback-read, or erase CA phase done (non-DQ-related, Table 5-4)
		CA_PROGRAM_CMD_ADDR_TRANSFERRED,  // program/copyback-write CA phase done; DQ data-in burst starts next
		DQ_DATA_IN_TRANSFERRED,           // program/copyback-write data-in burst done; SCT fires, confirm starts next
		DQ_DATA_OUT_TRANSFERRED,          // read/copyback-read data-out burst done
		/* M1.4a.  Two mandatory CA packets the M1.4 audit found entirely
		 * unmodeled (ONFI 6.0 Sec 5.9.6 and Table 5-1/6-2 respectively).
		 * Both are CA-only: they acquire/release SCAChannelArbiter's CA
		 * bus exactly like every other CA phase, are subject to the SAME
		 * cross-LUN contention queueing as any other CA dispatch, and do
		 * not touch the DQ bus. See SCATimingProfile.h's class comment
		 * for the full spec citations. */
		CA_READ_COLUMN_CHANGE_TRANSFERRED,  // mandatory Change Read Column Enhanced, after tR and before SCE (Sec 5.9.6)
		CA_PROGRAM_CONFIRM_TRANSFERRED,     // mandatory 10h confirm, after SCT and before tPROG (Table 5-1/6-2 Note 2)
		/* M1.4b.  SCE and SCT are themselves CA packets (Table 5-3), each
		 * with their own CA-bus occupancy, distinct from the DQ-bus EFFECT
		 * they trigger (SCAChannelArbiter::StartOrResumeDQBurst/
		 * TerminateDQBurst, unchanged). One enum value each serves BOTH
		 * read and write (and, for SCT, both program and copyback is N/A
		 * -- copyback has no DQ phase and so no SCE/SCT at all): the
		 * completion handler branches on dieBKE->ActiveCommand->CommandCode
		 * to decide what comes next. */
		CA_SCE_TRANSFERRED,                 // mandatory SCE packet, after the pre-DQ CA phase and before the DQ burst starts
		CA_SCT_TRANSFERRED                  // mandatory SCT packet, after the DQ burst ends and before confirm/completion
	};

	class NVMPHYONFINVDDR2 : public NVMPHYONFI
	{
	public:
		// device_stats is this PHY's own device's counters, owned by its SSDDevice.
		// Taken by reference at construction rather than reached statically, so
		// which device a command is counted against is visible at the call site.
		NVMPHYONFINVDDR2(const sim_object_id_type& id, ONFIChannelBase** channels,
			unsigned int ChannelCount, unsigned int chipsPerChannel, unsigned int DieNoPerChip, unsigned int PlaneNoPerDie,
			DeviceStats& device_stats);
		~NVMPHYONFINVDDR2() override;
		void SetupTriggers() override;
		void ValidateSimulationConfig() override;
		void StartSimulation() override;

		void SendCommandToChip(std::list<NVMTransactionFlash*>& transactionList) override;
		void ChangeFlashPageStatusForPreconditioning(const NVM::FlashMemory::PhysicalPageAddress& page_address, const LPA_type lpa) override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override;
		BusChannelStatus GetChannelStatus(flash_channel_ID_type channelID) override;
		NVM::FlashMemory::FlashChip* GetChip(flash_channel_ID_type channel_id, flash_chip_ID_type chip_id) override;
		LPA_type GetMetadata(flash_channel_ID_type channe_id, flash_chip_ID_type chip_id, flash_die_ID_type die_id, flash_plane_ID_type plane_id, flash_block_ID_type block_id, flash_page_ID_type page_id) override;//A simplification to decrease the complexity of GC execution! The GC unit may need to know the metadata of a page to decide if a page is valid or invalid. 
		bool HasSuspendedCommand(NVM::FlashMemory::FlashChip* chip) override;
		ChipStatus GetChipStatus(NVM::FlashMemory::FlashChip* chip) override;
		bool IsDieAvailable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID) override;
		bool IsDieSuspendable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID) override;
		sim_time_type ExpectedFinishTime(NVM::FlashMemory::FlashChip* chip) override;
		sim_time_type ExpectedFinishTime(NVMTransactionFlash* transaction);
		sim_time_type ExpectedTransferTime(NVMTransactionFlash* transaction);
		NVMTransactionFlash* IsChipBusyWithStream(NVMTransactionFlash* transaction);
		bool IsChipBusy(NVMTransactionFlash* transaction);
		void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, const void* status_info) override;
		void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, void* status_info) override;
	protected:
		// Borrowed, never owned; the SSDDevice that holds it outlives this PHY.
		DeviceStats& device_stats_;
	private:
		void transferReadDataFromChip(ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr);
		void performInterleavedCmdDataTransfer(NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* bookKeepingEntry);
		void sendResumeCommandToChip(NVM::FlashMemory::FlashChip* chip, ChipBookKeepingEntry* chipBKE);
		static void handleReadySignalFromChip(void* context, NVM::FlashMemory::FlashChip* chip, NVM::FlashMemory::Flash_Command* command);

		/* M1.3.  SCA dispatch/event counterparts, reached only when
		 * target_channel->ScaArbiter != nullptr (checked at the top of the
		 * public SendCommandToChip/ExecuteSimulatorEvent, which otherwise
		 * fall through to the Conventional code above, completely
		 * unchanged). Reuse the SAME DieBookKeepingEntry/ChipBookKeepingEntry
		 * bookkeeping, the SAME FlashChip/TSU integration points, and the
		 * SAME waiting-queue objects as the Conventional path -- only which
		 * channel-level resource(s) are acquired/released, and how the write
		 * path's single event splits into two, differ. */
		void sendCommandToChipSCA(std::list<NVMTransactionFlash*>& transaction_list);
		void executeSimulatorEventSCA(MQSimEngine::SimEvent* ev);
		void performInterleavedCmdDataTransferSCA(NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* bookKeepingEntry);
		void startDataInBurstSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE);
		/* M1.5a.  The ONE place any of the four mandatory-CA-packet
		 * dispatch functions below (startReadColumnChangeSCA, startSCESCA,
		 * startSCTSCA, startProgramConfirmSCA) decides what a packet
		 * actually costs, per SCAChannelArbiter's CA selection-window model
		 * (see SCAChannelArbiter.h): an immediate, zero-elapsed-time
		 * continuation of (chipId, dieId)'s own immediately preceding
		 * release costs only `packet_cost` (no fresh tCELCLK); anything
		 * else -- first use, or any real elapsed time since that LUN's own
		 * last release, including a queued/drained dispatch -- costs
		 * `packet_cost` PLUS a fresh tCELCLK, starting no earlier than that
		 * LUN's own earliest legal reassertion time (EarliestLegalReassertionTime,
		 * last_release + tCLKLCE + tCEH2). Acquires the CA bus as a side
		 * effect (every call site already did this unconditionally; kept
		 * here so the classification and the acquisition can never
		 * disagree about which LUN/instant they are for) and returns the
		 * ABSOLUTE simulated completion time to schedule the phase's own
		 * event at -- never a duration added to "now" at the call site,
		 * since "now" is not always when the phase actually starts (Gate 1
		 * findings F1/F2). */
		sim_time_type scheduleCAPhase(ONFIChannelBase* channel, flash_chip_ID_type chipId,
			flash_die_ID_type dieId, sim_time_type packet_cost);
		void transferReadDataFromChipSCA(ONFIChannelBase* channel, ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr);
		/* M1.4a.  Dispatches the mandatory Change Read Column Enhanced CA
		 * phase for ONE transaction (every plane of a multiplane read gets
		 * its own -- see SCATimingProfile.h). Called once the array read
		 * has completed for that transaction; queues on
		 * WaitingColumnChangeSCA if the CA bus is owned by a different
		 * LUN, exactly like every other "needs the CA bus now" dispatch
		 * attempt elsewhere in this file. On completion
		 * (CA_READ_COLUMN_CHANGE_TRANSFERRED), releases the CA bus and
		 * attempts transferReadDataFromChipSCA (which itself queues on the
		 * existing Waiting*ReadTX lists if the DQ bus is busy). */
		void startReadColumnChangeSCA(ONFIChannelBase* channel, ChipBookKeepingEntry* chipBKE, DieBookKeepingEntry* dieBKE, NVMTransactionFlash* tr);
		/* M1.4a.  Dispatches the mandatory 10h program-confirm CA phase,
		 * once per command (not per plane -- see SCATimingProfile.h).
		 * Called once the DQ data-in burst has terminated (SCT) for a
		 * SIMPLE program, or once the CA phase completes for a
		 * copyback-write (which has no DQ phase at all). Queues on
		 * WaitingProgramConfirmSCA if the CA bus is owned by a different
		 * LUN. On completion (CA_PROGRAM_CONFIRM_TRANSFERRED), releases
		 * the CA bus and only THEN calls EndCMDDataInXfer ->
		 * FlashChip::startCommandExecution (tPROG begins here, never
		 * before). */
		void startProgramConfirmSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE);
		/* M1.4b.  Dispatches the mandatory SCE CA phase, once per command
		 * (read or write; copyback never reaches this -- it has no DQ
		 * phase at all). Called after the pre-DQ CA phase completes:
		 * directly from CA_PROGRAM_CMD_ADDR_TRANSFERRED's non-copyback
		 * branch (write), and from CA_READ_COLUMN_CHANGE_TRANSFERRED
		 * (read, where dieBKE->PendingColumnChangeTransfer already holds
		 * the specific transaction this phase is for). Queues on
		 * WaitingSCESCA if the CA bus is owned by a different LUN. On
		 * completion (CA_SCE_TRANSFERRED), releases the CA bus and
		 * branches by CommandCode: read calls transferReadDataFromChipSCA
		 * (DQ-bus-gated, as before); write calls startDataInBurstSCA
		 * (likewise). */
		void startSCESCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE);
		/* M1.4b.  Dispatches the mandatory SCT CA phase, once per DQ burst
		 * that just ended (read or write). Called from DQ_DATA_IN_TRANSFERRED
		 * (write, replacing the old direct call to startProgramConfirmSCA)
		 * and from DQ_DATA_OUT_TRANSFERRED (read, replacing the old direct
		 * transaction-completion tail -- that finalization now happens in
		 * CA_SCT_TRANSFERRED's read branch instead, AFTER SCT's own CA
		 * phase, not before it). Queues on WaitingSCTSCA if the CA bus is
		 * owned by a different LUN. On completion (CA_SCT_TRANSFERRED),
		 * releases the CA bus and branches by CommandCode: read finalizes
		 * the transaction (copy data, broadcast completion, bookkeeping);
		 * write calls startProgramConfirmSCA. */
		void startSCTSCA(ONFIChannelBase* channel, NVM::FlashMemory::FlashChip* chip, DieBookKeepingEntry* dieBKE);
		/* M1.4a.  The shared waiting-queue drain cascade, called from the
		 * tail of every SCA event handler. Factored out of
		 * executeSimulatorEventSCA so CA_READ_COLUMN_CHANGE_TRANSFERRED's
		 * own early-return prologue (keyed to a transaction, not a
		 * DieBookKeepingEntry*) can call it too. */
		void drainSCAChannelTail(ONFIChannelBase* targetChannel, flash_channel_ID_type channel_id);
		/* Called from the one registered handleReadySignalFromChip (above)
		 * when the finishing command's channel is an SCA channel; not a
		 * separately-registered callback -- FlashChip::ConnectToChipReadySignal
		 * takes one raw function pointer per chip regardless of protocol, so
		 * the existing registration and the existing function are reused,
		 * and this is an ordinary helper it calls into. */
		static void handleReadySignalFromChipSCA(NVMPHYONFINVDDR2* self, NVM::FlashMemory::FlashChip* chip, NVM::FlashMemory::Flash_Command* command);

		ONFIChannelBase** channels;
		ChipBookKeepingEntry** bookKeepingTable;
		Flash_Transaction_Queue *WaitingReadTX, *WaitingGCRead_TX, *WaitingMappingRead_TX;
		std::list<DieBookKeepingEntry*> *WaitingCopybackWrites;

		/* M1.3.  SCA only. A program/copyback-write whose CA phase (command
		 * and address) has already completed, but whose DQ-phase (data-in)
		 * could not start immediately because a DIFFERENT LUN's burst was
		 * still ACTIVE on the (per-channel, shared) DQ bus -- see
		 * SCAChannelArbiter::StartOrResumeDQBurst. Drained whenever the DQ
		 * bus becomes IDLE, exactly as WaitingCopybackWrites is drained
		 * whenever the Conventional combined resource frees; this is what
		 * "no permanently stranded commands" means at the dispatch-engine
		 * level, not just within the arbiter's own state machine (Stage A). */
		std::list<DieBookKeepingEntry*> *WaitingDataInSCA;

		/* M1.4a.  A read/copyback-read transaction whose array read has
		 * completed but whose mandatory Change Read Column Enhanced CA
		 * phase could not start immediately because the CA bus was owned
		 * by a different LUN. Drained whenever the CA bus becomes IDLE,
		 * from executeSimulatorEventSCA's tail cascade, alongside
		 * WaitingCopybackWrites (both are CA-bus waiters). */
		std::list<NVMTransactionFlash*> *WaitingColumnChangeSCA;

		/* M1.4a.  A program/copyback-write command whose DQ data-in burst
		 * (or, for copyback, whose CA phase) has completed but whose
		 * mandatory 10h program-confirm CA phase could not start
		 * immediately because the CA bus was owned by a different LUN.
		 * Drained whenever the CA bus becomes IDLE, alongside
		 * WaitingCopybackWrites and WaitingColumnChangeSCA. Array
		 * execution (tPROG) is held off until this phase actually runs --
		 * see startProgramConfirmSCA. */
		std::list<DieBookKeepingEntry*> *WaitingProgramConfirmSCA;

		/* M1.4b.  A command (read or write) whose pre-DQ CA phase has
		 * completed but whose mandatory SCE CA phase could not start
		 * immediately because the CA bus was owned by a different LUN.
		 * One queue serves both directions -- for read, the specific
		 * transaction is recovered via dieBKE->PendingColumnChangeTransfer
		 * when the phase actually dispatches, so only the dieBKE itself
		 * needs to be queued here, exactly like the write case. Drained
		 * from drainSCAChannelTail alongside every other CA-bus waiter. */
		std::list<DieBookKeepingEntry*> *WaitingSCESCA;

		/* M1.4b.  A command (read or write) whose DQ burst has just ended
		 * but whose mandatory SCT CA phase could not start immediately
		 * because the CA bus was owned by a different LUN. For read, the
		 * specific transaction is dieBKE->ActiveTransfer, already set by
		 * transferReadDataFromChipSCA before the DQ burst began. Drained
		 * from drainSCAChannelTail. */
		std::list<DieBookKeepingEntry*> *WaitingSCTSCA;
	};
}

#endif // !NVMPHYONFINVDDR2_H
