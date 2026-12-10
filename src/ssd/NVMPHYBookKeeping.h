#ifndef NVMPHYBOOKKEEPING_H
#define NVMPHYBOOKKEEPING_H

#include <queue>
#include <list>
#include "../sim/Sim_Defs.h"
#include "../nvm_chip/FlashMemory/Flash_Command.h"
#include "NVMPHYONFI.h"
#include "NVMTransactionFlash.h"

namespace SSD_Components
{
	/* M1.1 (shared-PHY refactor, Step 3).  Per-die and per-chip command/data
	 * state, extracted unchanged from NVMPHYONFINVDDR2.h so the bookkeeping
	 * these structs own is a clearly separate component from the dispatch,
	 * event-scheduling and callback-delivery logic that consumes them (which
	 * stays in NVMPHYONFINVDDR2.cpp). No field, method, or semantic changed;
	 * this is a pure declaration move. */
	class DieBookKeepingEntry
	{
	public:
		NVM::FlashMemory::Flash_Command* ActiveCommand; //The current command that is executing on the die

		/*The current transactions that are being serviced. For the set of transactions in ActiveTransactions,
		there is one ActiveCommand that is geting executed on the die. Transaction is a FTL-level concept, and
		command is a flash chip-level concept*/
		std::list<NVMTransactionFlash*> ActiveTransactions;
		NVM::FlashMemory::Flash_Command* SuspendedCommand;
		std::list<NVMTransactionFlash*> SuspendedTransactions;
		NVMTransactionFlash* ActiveTransfer; //The current transaction

		/* M1.4a.  The transaction currently undergoing its mandatory
		 * Change Read Column Enhanced CA phase (ONFI 6.0 Sec 5.9.6),
		 * tracked separately from ActiveTransfer: a multiplane read can
		 * have ONE transaction's column-change in flight on the CA bus
		 * while a DIFFERENT transaction (same die) has its data-out
		 * burst in flight on the DQ bus at the same simulated instant --
		 * exactly the kind of overlap SCA exists to allow -- so reusing
		 * ActiveTransfer for both would let one silently overwrite the
		 * other. Always set immediately before use and read back in the
		 * same event's handler, same convention as ActiveTransfer itself
		 * (never explicitly reset to null between uses). */
		NVMTransactionFlash* PendingColumnChangeTransfer;

		/* M1.4b.  The transaction currently awaiting its mandatory SCT CA
		 * phase (and, once that completes, finalization), tracked
		 * separately from ActiveTransfer for the same reason as
		 * PendingColumnChangeTransfer above: TerminateDQBurst (freeing the
		 * DQ bus) happens at the START of DQ_DATA_OUT_TRANSFERRED, before
		 * SCT's own CA phase runs, so a DIFFERENT transaction (same die)
		 * can legally start its OWN data-out burst -- and overwrite
		 * ActiveTransfer -- while this one's SCT is still pending. Set by
		 * copying ActiveTransfer here and clearing ActiveTransfer, at the
		 * top of DQ_DATA_OUT_TRANSFERRED's handler, before startSCTSCA is
		 * called. */
		NVMTransactionFlash* PendingSCTTransfer;

		/* M1.5a.  SCA program data-loading deadline anchors (Gate 1 finding
		 * F3). ProgramCAPhaseEndTime is the simulated time the program's
		 * command/address CA phase (80h-Col-Row-12h, or its copyback-write
		 * equivalent) actually completed -- the "final 12h command CA_CLK
		 * edge" ONFI 6.0 Table 5-9's tCDL row is measured from (Fig 5-29).
		 * SceCompletionTime is the simulated time the SAME command's SCE
		 * packet actually completed, set regardless of whether SCE ran as
		 * an immediate continuation of the CA phase or was delayed by CA
		 * contention. startDataInBurstSCA reads both to compute the data-in
		 * burst's start as max(ProgramCAPhaseEndTime + t_CDL,
		 * SceCompletionTime + t_SCD + t_WPRE2, Simulator->Time()) --
		 * never used for Conventional or for SCA reads (which anchor their
		 * own, already-correct ReadDataOutSetupTime at SCE's completion
		 * directly, needing no separate anchor field). INVALID_TIME when
		 * not meaningful (read, erase, or before any program's CA phase has
		 * completed). */
		sim_time_type ProgramCAPhaseEndTime;
		sim_time_type SceCompletionTime;

		bool Free;
		bool Suspended;
		sim_time_type Expected_finish_time;
		sim_time_type RemainingExecTime;
		sim_time_type DieInterleavedTime;//If the command transfer is done in die-interleaved mode, the transfer time is recorded in this temporary variable

		void PrepareSuspend()
		{
			SuspendedCommand = ActiveCommand;
			RemainingExecTime = Expected_finish_time - Simulator->Time();
			SuspendedTransactions.insert(SuspendedTransactions.begin(), ActiveTransactions.begin(), ActiveTransactions.end());
			Suspended = true;
			ActiveCommand = nullptr;
			ActiveTransactions.clear();
			Free = true;
		}

		void PrepareResume()
		{
			ActiveCommand = SuspendedCommand;
			Expected_finish_time = Simulator->Time() + RemainingExecTime;
			ActiveTransactions.insert(ActiveTransactions.begin(), SuspendedTransactions.begin(), SuspendedTransactions.end());
			Suspended = false;
			SuspendedCommand = nullptr;
			SuspendedTransactions.clear();
			Free = false;
		}

		void ClearCommand()
		{
			delete ActiveCommand;
			ActiveCommand = nullptr;
			ActiveTransactions.clear();
			Free = true;
		}
	};

	class ChipBookKeepingEntry
	{
	public:
		ChipStatus Status;
		DieBookKeepingEntry* Die_book_keeping_records;
		sim_time_type Expected_command_exec_finish_time;
		sim_time_type Last_transfer_finish_time;
		bool HasSuspend;
		std::queue<DieBookKeepingEntry*> OngoingDieCMDTransfers;
		unsigned int WaitingReadTXCount;
		unsigned int No_of_active_dies;

		/* Suspending one die takes exactly one die out of execution, so the chip's
		 * active-die count falls by one and rises by one again on resume.  It used to
		 * be zeroed here instead, which discarded the count of every other die still
		 * executing on the chip, and the caller skipped this bookkeeping entirely
		 * when the command was no longer in OngoingDieCMDTransfers -- which it never
		 * is once it has started executing.
		 *
		 * The count is unsigned, so a decrement at zero wraps to a huge value rather
		 * than going negative and every later comparison silently reads the wrong
		 * answer.  That must fail where it happens rather than further downstream. */
		void PrepareSuspend()
		{
			if (No_of_active_dies == 0) {
				PRINT_ERROR("Suspending a die on a chip that has no die executing! The chip's "
					<< "active-die count is already zero, so suspend and resume are unbalanced.")
			}
			HasSuspend = true;
			No_of_active_dies--;
		}
		void PrepareResume() { HasSuspend = false; No_of_active_dies++; }
	};
}

#endif // !NVMPHYBOOKKEEPING_H
