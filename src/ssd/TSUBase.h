#ifndef TSUBASE_H
#define TSUBASE_H

#include <deque>
#include <list>
#include <unordered_map>
#include <vector>
#include "../sim/Sim_Defs.h"
#include "../sim/SimObject.h"
#include "../nvm_chip/FlashMemory/FlashChip.h"
#include "../sim/SimReporter.h"
#include "FTL.h"
#include "NVMPHYONFINVDDR2.h"
#include "Flash_Transaction_Queue.h"

namespace SSD_Components
{
enum class Flash_Scheduling_Type
{
	OUT_OF_ORDER,
	PRIORITY_OUT_OF_ORDER
};
class FTL;
class TSUBase : public MQSimEngine::SimObject
{
public:
	TSUBase(const sim_object_id_type &id,
		FTL *ftl,
		NVMPHYONFINVDDR2 *NVMController,
		Flash_Scheduling_Type Type,
		Flash_Technology_Type flashTechnology,
		unsigned int Channel_no,
		unsigned int chipsPerChannel,
		unsigned int DieNoPerChip,
		unsigned int PlaneNoPerDie,
		bool eraseSuspensionEnabled,
		bool programSuspensionEnabled,
		bool oneShotProgrammingEnabled,
		sim_time_type WriteReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForWrite);
	virtual ~TSUBase();
	void SetupTriggers();

	/*When an MQSim needs to send a set of transactions for execution, the following
	* three funcitons should be invoked in this order:
	* PrepareForTransactionSubmit()
	* SubmitTransaction(transaction)
	* .....
	* SubmitTransaction(transaction)
	* Schedule()
	*
	* The above mentioned mechanism helps to exploit die-level and plane-level parallelism.
	* More precisely, first the transactions are queued and then, when the Schedule function
	* is invoked, the TSU has that opportunity to schedule them together to exploit multiplane
	* and die-interleaved execution.
	*/
	void PrepareForTransactionSubmit()
	{
		opened_scheduling_reqs++;
		if (opened_scheduling_reqs > 1)
		{
			return;
		}
		/* Do not clear transaction_receive_slots - deferred transactions (queue full) must persist for retry */
	}

	void SubmitTransaction(NVMTransactionFlash *transaction)
	{
		transaction_receive_slots.push_back(transaction);
	}

	virtual void Schedule() = 0;
	/* Write-staging support (DataCacheManagerFlashSimple). Schedule() only
	 * ever processes transaction_receive_slots -- a batch of transactions
	 * just submitted via PrepareForTransactionSubmit/SubmitTransaction -- so
	 * it is a no-op when nothing new was submitted, exactly the case here:
	 * a transaction already queued can become ready (see
	 * NVMTransactionFlashWR::StagingTransferPending) from an event this
	 * class has no other visibility into, with nothing newly submitted.
	 * Re-triggers a scheduling attempt for every chip, the same way
	 * handleChannelIdleSignal/handleChipIdleSignal already do in response to
	 * an actual idle signal -- this is the same action, invoked directly
	 * rather than waiting for one of those signals to fire on its own,
	 * which (confirmed) may never happen if nothing else is active on the
	 * affected chip. */
	void RetryPendingTransactions()
	{
		for (unsigned int ch = 0; ch < channel_count; ch++) {
			for (unsigned int c = 0; c < chipsPerChannel; c++) {
				/* Same guard handleChipIdleSignal itself uses: processChipRequests
				 * must never be invoked for a chip whose channel is already mid
				 * transfer.  Checked per chip: a dispatch to one chip occupies the
				 * channel shared with the others. */
				if (_NVMController->GetChannelStatus(ch) != BusChannelStatus::IDLE) {
					break;
				}
				processChipRequests(_NVMController->GetChip(ch, c));
			}
		}
	}
	/** Total sectors of user IO transactions in UserReadTRQueue + UserWriteTRQueue (for backpressure). */
	virtual unsigned int GetTotalUserQueueDepthInSectors() const = 0;
	/* Stage B2 physical-quiescence barrier.  True iff ANY transaction is
	 * currently queued anywhere in this TSU -- the staging list
	 * (transaction_receive_slots) or any per-(channel,chip[,priority]) queue
	 * of any of the seven transaction types. Read-only; does not affect
	 * scheduling. A transaction can sit in a queue with no SimEvent of its
	 * own (e.g. blocked on RelatedRead), so this is checked by queue
	 * occupancy, not by any event-pending count. */
	virtual bool HasOutstandingTransactions() const = 0;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event);
	virtual void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter &xmlwriter);

protected:
	FTL *ftl;
	NVMPHYONFINVDDR2 *_NVMController;
	Flash_Scheduling_Type type;
	unsigned int channel_count;
	unsigned int chipsPerChannel;
	unsigned int die_no_per_chip;
	unsigned int plane_no_per_die;
	bool eraseSuspensionEnabled, programSuspensionEnabled;
	sim_time_type writeReasonableSuspensionTimeForRead;
	sim_time_type eraseReasonableSuspensionTimeForRead;
	sim_time_type eraseReasonableSuspensionTimeForWrite;
	flash_chip_ID_type *Round_robin_turn_of_channel;

	/* Deferred transactions (queue full) must persist across calls for retry, so
	 * this one is genuinely TSU state and stays a member. */
	std::list<NVMTransactionFlash *> transaction_receive_slots;
	/* transaction_dispatch_slots used to live here.  It held only per-invocation
	 * scratch, and because dispatch is synchronously re-entrant a nested call
	 * cleared the outer call's command list (N-35).  Each dispatch now declares
	 * its own local list; there is no shared dispatch scratch left to alias. */

	/* Max transactions per (channel,chip) user IO queue; 0 = unlimited.
	 *
	 * WAS 50, and that bound is not free: anything a full chip queue cannot take is parked
	 * in the ONE global transaction_receive_slots list, and every Schedule() -- one per
	 * transaction completion -- re-walks that whole list looking for an entry that now
	 * fits (TSUOutOfOrder::Schedule, TSUPriorityOutOfOrder::Schedule). That is
	 * O(deferred x completions), and it presents as the simulator freezing at a fixed
	 * completion count rather than as an error.
	 *
	 * Measured on this tree, 512 KiB writes at queue depth 64 on the repository
	 * ssdconfig.xml, cap 50 against cap 0:
	 *
	 *     requests   cap 50     cap 0
	 *          250      3.0 s     -
	 *          500      5.9 s     -
	 *         1000     14.6 s     8.1 s
	 *         2000     45.0 s    15.4 s
	 *
	 * Doubling the burst costs 2.0x, 2.5x, 3.1x with the cap and 1.9x without it: the
	 * bounded version is superlinear in burst depth, the unbounded one is linear.
	 *
	 * The result files are BYTE-IDENTICAL at 250, 1000 and 2000 requests, so on these
	 * configurations the cap changes how much work the simulator does and not what it
	 * simulates. That is what makes lifting it safe rather than a modelling change.
	 *
	 * A bounded per-chip queue is a legitimate device-model choice; what it needs to be
	 * usable is PER-CHIP deferral rather than one global list, so that a completion only
	 * re-examines the entries that could now fit. That is a TSU restructuring, not a
	 * constant, and it is on the queued-defect list rather than done here. */
	const unsigned int Max_Transactions_Per_Chip_Queue = 0;

	struct WordlineBufferKey
	{
		flash_channel_ID_type ChannelID;
		flash_chip_ID_type ChipID;
		flash_die_ID_type DieID;
		flash_plane_ID_type PlaneID;
		flash_block_ID_type BlockID;
		unsigned int WordlineID;
		bool operator==(const WordlineBufferKey& other) const
		{
			return ChannelID == other.ChannelID &&
				ChipID == other.ChipID &&
				DieID == other.DieID &&
				PlaneID == other.PlaneID &&
				BlockID == other.BlockID &&
				WordlineID == other.WordlineID;
		}
	};
	struct WordlineBufferKeyHash
	{
		std::size_t operator()(const WordlineBufferKey& key) const
		{
			std::size_t h = key.ChannelID;
			h = (h * 131u) ^ key.ChipID;
			h = (h * 131u) ^ key.DieID;
			h = (h * 131u) ^ key.PlaneID;
			h = (h * 131u) ^ key.BlockID;
			h = (h * 131u) ^ key.WordlineID;
			return h;
		}
	};
	struct ChipDieKey
	{
		flash_channel_ID_type ChannelID;
		flash_chip_ID_type ChipID;
		flash_die_ID_type DieID;
		bool operator==(const ChipDieKey& other) const
		{
			return ChannelID == other.ChannelID && ChipID == other.ChipID && DieID == other.DieID;
		}
	};
	struct ChipDieKeyHash
	{
		std::size_t operator()(const ChipDieKey& key) const
		{
			return (static_cast<std::size_t>(key.ChannelID) << 20)
				^ (static_cast<std::size_t>(key.ChipID) << 10)
				^ static_cast<std::size_t>(key.DieID);
		}
	};
	struct BufferedWriteEntry
	{
		NVMTransactionFlashWR* Transaction;
	};

	/* Event parameters for OneShotBufferExpirationEventType. Carries the
	 * deadline this specific event was created for, alongside the key, so
	 * the handler can tell "a NEW episode for this same key registered its
	 * own, later deadline" (wordlineDeadlines[key] != ExpectedDeadline) apart
	 * from "no episode for this key is pending at all" (not found) -- a bare
	 * key cannot make that distinction, since map lookup by key alone finds
	 * whichever episode currently owns it, which need not be the one that
	 * scheduled this event. */
	struct OneShotExpirationEventParams
	{
		WordlineBufferKey Key;
		sim_time_type ExpectedDeadline;
	};

	/* N-45.  A one-shot bundle that was selected, had its transactions stamped,
	 * was removed from the wordline buffers and was sealed at the FTL -- but
	 * could not be issued, because the seal re-entered dispatch and something
	 * else took the target die in the meantime.
	 *
	 * Such a bundle is PREPARED_AND_SEALED_BUT_UNISSUED.  It is past the point
	 * of no return: the buffers it came from no longer hold its transactions,
	 * the wordline it belongs to is already sealed at the block manager, and
	 * re-sealing is not idempotent in the direction that matters (a second seal
	 * for the same wordline is a no-op, so the bundle can never be recreated).
	 * It is therefore held verbatim -- same transactions, same order, same
	 * grouping -- until the die is free, and then issued unchanged.
	 *
	 * It is deliberately NOT returned to wordlineWriteBuffers, not returned to
	 * a Flash_Transaction_Queue, never merged with later arrivals, and never
	 * re-selected.  Those are the identity guarantees the state exists to make. */
	struct PreparedOneShotBundle
	{
		std::list<NVMTransactionFlash*> Transactions;
	};

	bool oneShotProgrammingEnabled;
	unsigned int oneShotBundleSize;
	sim_time_type oneShotBufferTimeout;
	std::unordered_map<WordlineBufferKey, std::vector<BufferedWriteEntry>, WordlineBufferKeyHash> wordlineWriteBuffers;
	std::unordered_map<WordlineBufferKey, sim_time_type, WordlineBufferKeyHash> wordlineDeadlines;
	std::unordered_map<ChipDieKey, std::vector<WordlineBufferKey>, ChipDieKeyHash> wordlineKeysByChipDie;

	/* Held bundles per die, oldest first.  Fresh selection skips a die that
	 * holds a bundle, but a nested dispatch on the same die (seal -> GC ->
	 * re-entry) can seal a second one; both are kept and issued in order.
	 * An empty queue is erased.  A map rather than a per-die array because
	 * the common case is empty and the key type already exists. */
	std::unordered_map<ChipDieKey, std::deque<PreparedOneShotBundle>, ChipDieKeyHash> preparedOneShotBundles;
	unsigned long preparedOneShotHolds;
	unsigned long preparedOneShotIssues;

	static const int OneShotBufferExpirationEventType = 10001;

	virtual bool serviceReadTransaction(NVM::FlashMemory::FlashChip *chip) = 0;
	virtual bool serviceWriteTransaction(NVM::FlashMemory::FlashChip *chip) = 0;
	virtual bool serviceEraseTransaction(NVM::FlashMemory::FlashChip *chip) = 0;
	bool issueCommandToChip(Flash_Transaction_Queue *sourceQueue1, Flash_Transaction_Queue *sourceQueue2, Transaction_Type transactionType, bool suspensionRequired);
	void bufferWriteTransactions(Flash_Transaction_Queue* sourceQueue);
	bool dispatchOneShotForChip(NVM::FlashMemory::FlashChip* chip, WordlineBufferKey* key, bool forcePartial);

	/* N-45 support.  oneShotDieAvailable asks the question the PHY itself asks
	 * before accepting a command; holdPreparedOneShotBundle takes ownership of a
	 * bundle that cannot be issued; issuePreparedOneShotBundle sends a held one
	 * back out unchanged and reports whether it went. */
	bool oneShotDieAvailable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID);
	void holdPreparedOneShotBundle(const ChipDieKey& key, std::list<NVMTransactionFlash*>& bundle);
	bool issuePreparedOneShotBundle(NVM::FlashMemory::FlashChip* chip, const ChipDieKey& key);

	void handleOneShotExpirationEvent(MQSimEngine::SimEvent* event);
	WordlineBufferKey* makeWordlineKey(const NVMTransactionFlash* transaction);
	/* M2.3 Checkpoint 2 (Step 4, one-shot compatibility).  oneShotBundleSize
	 * itself remains the one, device-wide, native-technology constant it
	 * has always been -- native blocks sharing a plane with a PSLC-mode
	 * block still need their own 3/4-page bundling untouched. These two
	 * overloads answer a narrower question for one specific wordline/
	 * transaction: if ITS target block is in PSLC mode, the bundle size
	 * for THAT wordline is 1 (one bit-plane per cell, no multi-page
	 * wordline bundling is physically possible); otherwise it is the
	 * unchanged global oneShotBundleSize. No existing call site's result
	 * changes unless a block it addresses has actually been marked PSLC
	 * mode -- which no live allocation path does. */
	unsigned int EffectiveOneShotBundleSize(const NVMTransactionFlash* transaction) const;
	unsigned int EffectiveOneShotBundleSize(const WordlineBufferKey& key) const;
	/* Physical wordline identity: a property of the NAND array's own
	 * physical layout, not of the density mode any block is currently being
	 * operated in. oneShotBundleSize (this device's native-technology
	 * bits-per-cell, set once from flashTechnology at construction and never
	 * density-mode-dependent) is the correct divisor for recovering it from
	 * a raw physical page ID -- for ANY block, PSLC or native -- because
	 * PslcCapacityModel's own PhysicalPageIdForLogicalWrite strides a PSLC
	 * block's physical page IDs by exactly this same bits-per-cell constant
	 * (src/ssd/PslcCapacityModel.h), so dividing back out by it recovers the
	 * true row regardless of which mode produced the page ID.
	 * EffectiveOneShotBundleSize answers an unrelated question (how many
	 * bit-planes THIS transaction's own block can bundle into one program
	 * command right now, which is 1 for a PSLC block) and must never be used
	 * for this. */
	unsigned int PhysicalWordlineDivisor() const { return oneShotBundleSize; }
	static void handleTransactionServicedSignalFromPHY(void *context, NVMTransactionFlash *transaction);
	static void handleChannelIdleSignal(void *context, flash_channel_ID_type);
	static void handleChipIdleSignal(void *context, NVM::FlashMemory::FlashChip *chip);
	int opened_scheduling_reqs;
	void processChipRequests(NVM::FlashMemory::FlashChip* chip)
	{
		if (!serviceReadTransaction(chip)) {
			if (!serviceWriteTransaction(chip)) {
				serviceEraseTransaction(chip);
			}
		}
	}

private:
	bool transactionIsReady(NVMTransactionFlash* transaction)
	{
		switch (transaction->type)
		{
		case Transaction_Type::READ:
			return true;
		case Transaction_Type::WRITE:
			return static_cast<NVMTransactionFlashWR*>(transaction)->RelatedRead == nullptr
				&& !static_cast<NVMTransactionFlashWR*>(transaction)->StagingTransferPending;
		case Transaction_Type::ERASE:
			return static_cast<NVMTransactionFlashER*>(transaction)->Page_movement_activities.size() == 0;
		default:
			return true;
		}
	}
};
} // namespace SSD_Components

#endif //TSUBASE_H
