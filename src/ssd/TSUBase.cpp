#include <algorithm>
#include <stdexcept>
#include <string>
#include "TSUBase.h"
#include "NVMTransactionFlashWR.h"
#include "../nvm_chip/FlashMemory/FlashParameterSet.h"
#include "FlashBlockManagerBase.h"

#define TRTOSTR(TR) (TR->Type == Transaction_Type::READ ? "Read, " : (TR->Type == Transaction_Type::WRITE ? "Write, " : "Erase, ") )

namespace SSD_Components
{

	TSUBase::TSUBase(const sim_object_id_type& id,
		FTL* ftl,
		NVMPHYONFINVDDR2* NVMController,
		Flash_Scheduling_Type Type,
		Flash_Technology_Type flashTechnology,
		unsigned int ChannelCount,
		unsigned int chipsPerChannel,
		unsigned int DieNoPerChip,
		unsigned int PlaneNoPerDie,
		bool EraseSuspensionEnabled,
		bool ProgramSuspensionEnabled,
		bool OneShotProgrammingEnabled,
		sim_time_type WriteReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForRead,
		sim_time_type EraseReasonableSuspensionTimeForWrite)
		:	SimObject(id),
			ftl(ftl),
			_NVMController(NVMController),
			type(Type),
			channel_count(ChannelCount),
			chipsPerChannel(chipsPerChannel),
			die_no_per_chip(DieNoPerChip),
			plane_no_per_die(PlaneNoPerDie),
			eraseSuspensionEnabled(EraseSuspensionEnabled),
			programSuspensionEnabled(ProgramSuspensionEnabled),
			writeReasonableSuspensionTimeForRead(WriteReasonableSuspensionTimeForRead),
			eraseReasonableSuspensionTimeForRead(EraseReasonableSuspensionTimeForRead),
			eraseReasonableSuspensionTimeForWrite(EraseReasonableSuspensionTimeForWrite),
			oneShotProgrammingEnabled(OneShotProgrammingEnabled),
			oneShotBundleSize(1),
			oneShotBufferTimeout(5000000000),
			preparedOneShotHolds(0),
			preparedOneShotIssues(0),
			opened_scheduling_reqs(0)
	{
		Round_robin_turn_of_channel = new flash_chip_ID_type[channel_count];
		for (unsigned int channelID = 0; channelID < channel_count; channelID++) {
			Round_robin_turn_of_channel[channelID] = 0;
		}

		switch (flashTechnology) {
		case Flash_Technology_Type::TLC:
			oneShotBundleSize = 3;
			break;
		case Flash_Technology_Type::QLC:
			oneShotBundleSize = 4;
			break;
		default:
			oneShotBundleSize = 1;
			oneShotProgrammingEnabled = false;
			break;
		}
	}

	TSUBase::~TSUBase()
	{
		delete[] Round_robin_turn_of_channel;
	}

	void TSUBase::SetupTriggers()
	{
		SimObject::SetupTriggers();
		_NVMController->ConnectToTransactionServicedSignal(handleTransactionServicedSignalFromPHY, this);
		_NVMController->ConnectToChannelIdleSignal(handleChannelIdleSignal, this);
		_NVMController->ConnectToChipIdleSignal(handleChipIdleSignal, this);
	}

	void TSUBase::handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction)
	{
		(void)context;
		(void)transaction;
	}

	void TSUBase::handleChannelIdleSignal(void* context, flash_channel_ID_type channelID)
	{
		TSUBase* self = static_cast<TSUBase*>(context);
		for (unsigned int i = 0; i < self->chipsPerChannel; i++) {
			self->processChipRequests(self->_NVMController->GetChip(channelID, self->Round_robin_turn_of_channel[channelID]));
			self->Round_robin_turn_of_channel[channelID] = (flash_chip_ID_type)(self->Round_robin_turn_of_channel[channelID] + 1) % self->chipsPerChannel;

			if (self->_NVMController->GetChannelStatus(channelID) == BusChannelStatus::BUSY) {
				break;
			}
		}
		if (self->transaction_receive_slots.size() > 0) {
			self->opened_scheduling_reqs = 1;
			self->Schedule();
		}
	}
	
	void TSUBase::handleChipIdleSignal(void* context, NVM::FlashMemory::FlashChip* chip)
	{
		TSUBase* self = static_cast<TSUBase*>(context);
		if (self->_NVMController->GetChannelStatus(chip->ChannelID) == BusChannelStatus::IDLE) {
			self->processChipRequests(chip);
		}
		if (self->transaction_receive_slots.size() > 0) {
			self->opened_scheduling_reqs = 1;
			self->Schedule();
		}
	}

	void TSUBase::ReportResultsInXML(std::string, Utils::XmlWriter&)
	{
	}

	void TSUBase::ExecuteSimulatorEvent(MQSimEngine::SimEvent* event)
	{
		if (event != nullptr && event->Type == OneShotBufferExpirationEventType) {
			handleOneShotExpirationEvent(event);
		}
	}

	// ---------------------------------------------------------------------------
	// issueCommandToChip
	//
	// For one-shot WRITE: buffer incoming transactions, then proactively dispatch
	// any wordline bundles that are full (or expired).  The baseline multiplane
	// path is unchanged for READs, ERASEs, and non-one-shot WRITEs.
	// ---------------------------------------------------------------------------
	bool TSUBase::issueCommandToChip(Flash_Transaction_Queue *sourceQueue1, Flash_Transaction_Queue *sourceQueue2, Transaction_Type transactionType, bool suspensionRequired)
	{		
		// Capture the target chip from the queue heads before buffering
		// drains the queues (all transactions in a per-chip queue share
		// the same channel + chip).
		flash_channel_ID_type targetChannel = -1;
		flash_chip_ID_type targetChipID = -1;
		bool hasTarget = false;

		if (sourceQueue1 != nullptr && sourceQueue1->size() > 0) {
			targetChannel = sourceQueue1->front()->address.ChannelID;
			targetChipID = sourceQueue1->front()->address.ChipID;
			hasTarget = true;
		}
		else if (sourceQueue2 != nullptr && sourceQueue2->size() > 0) {
			targetChannel = sourceQueue2->front()->address.ChannelID;
			targetChipID = sourceQueue2->front()->address.ChipID;
			hasTarget = true;
		}

		if (!hasTarget)
			return false;
		
		NVM::FlashMemory::FlashChip* chip = _NVMController->GetChip(targetChannel, targetChipID);

		if (transactionType == Transaction_Type::WRITE && oneShotProgrammingEnabled && oneShotBundleSize > 1) {
			bufferWriteTransactions(sourceQueue1);
			bufferWriteTransactions(sourceQueue2);

			bool dispatched = dispatchOneShotForChip(chip, nullptr, false);
			
			return dispatched;
		}

		// ------ baseline multiplane dispatch ------
		// Build (DieID, PageID) index in one pass; search by die only.
		//
		// DETERMINISTIC SCHEDULING CONTRACT (see docs/TSU_SCHEDULING_DETERMINISM.md
		// for the full rationale and the controlled experiment that motivated
		// this). dieToPageToTr itself stays an unordered_map -- it is still the
		// right tool for O(1) (DieID, PageID) lookup -- but its OWN iteration
		// order must never be what decides which page group's transactions get
		// this round's dispatch slots: that is a standard-library
		// implementation detail (bucket count/growth policy), not something
		// this scheduler's own behavior should depend on. pageEncounterOrder
		// records, per die, the order in which distinct pages are FIRST seen
		// while walking the source queues -- sourceQueue1 in full, then
		// sourceQueue2 -- which is exactly this scheduler's own existing
		// source-queue precedence, made explicit rather than left to
		// coincide (or not) with a hash table's own bucket order. Only
		// pageEncounterOrder's own vector is ever iterated below; dieToPageToTr
		// remains lookup-only.
		using PageToTr = std::vector<NVMTransactionFlash*>;
		std::unordered_map<flash_die_ID_type, std::unordered_map<flash_page_ID_type, PageToTr>> dieToPageToTr;
		std::unordered_map<NVMTransactionFlash*, Flash_Transaction_Queue*> transactionOwnerQueue;
		std::unordered_map<flash_die_ID_type, std::vector<flash_page_ID_type>> pageEncounterOrder;

		auto indexQueue = [this, &dieToPageToTr, &transactionOwnerQueue, &pageEncounterOrder](Flash_Transaction_Queue* q) {
			if (q == nullptr) return;
			for (NVMTransactionFlash* tr : *q) {
				if (!transactionIsReady(tr)) continue;
				auto owner = transactionOwnerQueue.find(tr);
				if (owner != transactionOwnerQueue.end() && owner->second != q) {
					throw std::logic_error("A flash transaction is present in more than one scheduling queue");
				}
				transactionOwnerQueue.emplace(tr, q);
				auto& pageMap = dieToPageToTr[tr->address.DieID];
				if (pageMap.find(tr->address.PageID) == pageMap.end()) {
					pageEncounterOrder[tr->address.DieID].push_back(tr->address.PageID);
				}
				pageMap[tr->address.PageID].push_back(tr);
			}
		};
		indexQueue(sourceQueue1);
		indexQueue(sourceQueue2);

		flash_die_ID_type startDie = (sourceQueue1 != nullptr && sourceQueue1->size() > 0)
			? sourceQueue1->front()->address.DieID
			: sourceQueue2->front()->address.DieID;

		for (unsigned int i = 0; i < die_no_per_chip; i++)
		{
			flash_die_ID_type tryDie = static_cast<flash_die_ID_type>((startDie + i) % die_no_per_chip);
			auto dieIt = dieToPageToTr.find(tryDie);
			if (dieIt == dieToPageToTr.end())
				continue;

			auto orderIt = pageEncounterOrder.find(tryDie);
			if (orderIt == pageEncounterOrder.end()) {
				throw std::logic_error("TSUBase::issueCommandToChip: a die present in dieToPageToTr has no "
					"corresponding pageEncounterOrder entry -- these two containers must always be populated "
					"together by indexQueue, so this indicates a logic error in this function, not a runtime "
					"condition that can legitimately occur.");
			}

			for (flash_page_ID_type pageID : orderIt->second)
			{
				auto pageIt = dieIt->second.find(pageID);
				if (pageIt == dieIt->second.end()) {
					throw std::logic_error("TSUBase::issueCommandToChip: a page ID present in pageEncounterOrder "
						"has no corresponding dieToPageToTr entry -- these two containers must always be "
						"populated together by indexQueue.");
				}
				PageToTr& trList = pageIt->second;
				if (trList.empty()) continue;

				unsigned int planeVector = 0;
				/* N-35.  The list a dispatch is assembling is INVOCATION-OWNED, not
				 * shared TSU state.  Dispatch is synchronously re-entrant -- sealing a
				 * one-shot wordline can exhaust a write frontier, which triggers
				 * garbage collection, which submits transactions and re-enters
				 * dispatch -- and while this was a member the nested call cleared the
				 * list the outer call was still holding.  A local cannot be reached by
				 * a nested invocation at all. */
				std::list<NVMTransactionFlash*> dispatch_slots;
				for (NVMTransactionFlash* tr : trList)
				{
					if (!(planeVector & (1u << tr->address.PlaneID)))
					{
						tr->suspendRequired = suspensionRequired;
						planeVector |= 1u << tr->address.PlaneID;
						dispatch_slots.push_back(tr);
						DEBUG(issueCntr++ << ": " << Simulator->Time() << " Issueing Transaction - Type:" << TRTOSTR(tr) << ", PPA:" << tr->PPA << ", LPA:" << tr->LPA << ", Channel: " << tr->address.ChannelID << ", Chip: " << tr->address.ChipID);
						if (dispatch_slots.size() >= plane_no_per_die)
							break;
					}
				}
				if (dispatch_slots.empty()) continue;

				for (NVMTransactionFlash* tr : dispatch_slots)
				{
					auto owner = transactionOwnerQueue.find(tr);
					if (owner == transactionOwnerQueue.end() || owner->second == nullptr) {
						throw std::logic_error("Cannot determine the owner queue of a dispatched flash transaction");
					}
					owner->second->Remove(tr);
				}
				_NVMController->SendCommandToChip(dispatch_slots);
				return true;
			}
		}

		return false;
	}

	// ---------------------------------------------------------------------------
	// EffectiveOneShotBundleSize -- see the Step-4 comment in TSUBase.h.
	// ---------------------------------------------------------------------------
	unsigned int TSUBase::EffectiveOneShotBundleSize(const NVMTransactionFlash* transaction) const
	{
		PlaneBookKeepingType* plane_record = ftl->BlockManager->GetPlaneBookkeepingEntry(transaction->address);
		if (plane_record->Blocks[transaction->address.BlockID].Mode == BlockDensityMode::PSLC) {
			return 1;
		}
		return oneShotBundleSize;
	}

	unsigned int TSUBase::EffectiveOneShotBundleSize(const WordlineBufferKey& key) const
	{
		NVM::FlashMemory::PhysicalPageAddress addr;
		addr.ChannelID = key.ChannelID;
		addr.ChipID = key.ChipID;
		addr.DieID = key.DieID;
		addr.PlaneID = key.PlaneID;
		PlaneBookKeepingType* plane_record = ftl->BlockManager->GetPlaneBookkeepingEntry(addr);
		if (plane_record->Blocks[key.BlockID].Mode == BlockDensityMode::PSLC) {
			return 1;
		}
		return oneShotBundleSize;
	}

	// ---------------------------------------------------------------------------
	// makeWordlineKey
	// ---------------------------------------------------------------------------
	TSUBase::WordlineBufferKey* TSUBase::makeWordlineKey(const NVMTransactionFlash* transaction)
	{
		return new WordlineBufferKey{
			transaction->address.ChannelID,
			transaction->address.ChipID,
			transaction->address.DieID,
			transaction->address.PlaneID,
			transaction->address.BlockID,
			/* Physical wordline identity -- see PhysicalWordlineDivisor's own
			 * comment. Previously divided by EffectiveOneShotBundleSize(transaction)
			 * (1 for a PSLC block), which conflated this with programming
			 * bundle size and produced a WordlineID that could numerically
			 * collide with an unrelated native wordline (confirmed: QLC
			 * native PageID=16 and PSLC PageID=4 both computed WordlineID=4
			 * under the old formula, despite addressing physical wordlines 4
			 * and 1 respectively). */
			static_cast<unsigned int>(transaction->address.PageID / PhysicalWordlineDivisor())
		};
	}

	// ---------------------------------------------------------------------------
	// bufferWriteTransactions
	//
	// Moves all ready WRITE transactions from a per-chip source queue into the
	// per-wordline write buffers.  Sets a deadline for each new wordline entry.
	// ---------------------------------------------------------------------------
	void TSUBase::bufferWriteTransactions(Flash_Transaction_Queue* sourceQueue)
	{
		if (sourceQueue == nullptr) {
			return;
		}
		for (Flash_Transaction_Queue::iterator it = sourceQueue->begin(); it != sourceQueue->end();) {
			NVMTransactionFlash* transaction = *it;
			if (!transactionIsReady(transaction) || transaction->type != Transaction_Type::WRITE) {
				it++;
				continue;
			}
			WordlineBufferKey* key = makeWordlineKey(transaction);
			wordlineWriteBuffers[*key].push_back({ static_cast<NVMTransactionFlashWR*>(transaction) });
			if (wordlineDeadlines.find(*key) == wordlineDeadlines.end()) {
				sim_time_type deadline = Simulator->Time() + oneShotBufferTimeout;
				wordlineDeadlines[*key] = deadline;
				/* The deadline is carried in the event's own parameters (not
				 * just the bare key) so the handler can tell "a NEW episode
				 * for this same key registered its own, later deadline" apart
				 * from "no episode for this key is pending at all" -- see
				 * handleOneShotExpirationEvent's own comment. */
				OneShotExpirationEventParams* params = new OneShotExpirationEventParams{ *key, deadline };
				Simulator->RegisterSimEvent(deadline, this, params, OneShotBufferExpirationEventType);
				ChipDieKey cdk = { key->ChannelID, key->ChipID, key->DieID };
				wordlineKeysByChipDie[cdk].push_back(*key);
				delete key;
			} else {
				delete key;
			}
			sourceQueue->Remove(it++);
		}

	}

	// ---------------------------------------------------------------------------
	// N-45 -- prepared-bundle hold
	//
	// dispatchOneShotForChip selects a bundle while the die is free, then seals
	// it.  SealOneShotWordline can exhaust the write frontier, take a new block,
	// and enter garbage collection, which submits transactions and re-enters the
	// scheduler synchronously -- and that nested dispatch can issue a command to
	// the very die this invocation is preparing for.  By the time control comes
	// back, the availability that justified the selection is stale.  The PHY
	// treats a command to a busy die as a fatal error, so the send must be
	// preceded by a fresh check against the state as it now is.
	//
	// The bundle cannot simply be abandoned and rebuilt later.  Its transactions
	// were already removed from wordlineWriteBuffers and wordlineDeadlines before
	// the seal, and the seal itself advanced the write frontier past the wordline
	// -- SealOneShotWordline returns early on a second call for the same wordline,
	// so the sealing is not repeatable.  The only correct action is to keep the
	// bundle exactly as it was prepared and issue it, unchanged, when the die is
	// free again.
	// ---------------------------------------------------------------------------
	bool TSUBase::oneShotDieAvailable(NVM::FlashMemory::FlashChip* chip, flash_die_ID_type dieID)
	{
		// Die granularity, not chip.  A chip is non-IDLE while any of its dies is
		// active, but SendCommandToChip only rejects a command whose own die is
		// busy; testing chip status would hold bundles that were perfectly legal
		// to send and would change scheduling well beyond this defect.
		return _NVMController->IsDieAvailable(chip, dieID);
	}

	void TSUBase::holdPreparedOneShotBundle(const ChipDieKey& key, std::list<NVMTransactionFlash*>& bundle)
	{
		// Cardinality: one prepared bundle per die, and this is where that is
		// enforced rather than assumed.  A die holding a bundle is skipped by
		// fresh selection in dispatchOneShotForChip, so a second bundle for the
		// same die cannot be built; if one ever is, the bundle already here would
		// be silently dropped and its writes lost, which must be a loud stop.
		if (preparedOneShotBundles.find(key) != preparedOneShotBundles.end()) {
			PRINT_ERROR("TSU: a second one-shot bundle was prepared for channel "
				<< key.ChannelID << ", chip " << key.ChipID << ", die " << key.DieID
				<< " while an earlier prepared bundle for that die was still unissued."
				" Fresh selection is supposed to skip a die that holds a prepared"
				" bundle, so this means that invariant was broken.")
		}

		PreparedOneShotBundle& held = preparedOneShotBundles[key];
		held.Transactions.swap(bundle);
		preparedOneShotHolds++;
	}

	bool TSUBase::issuePreparedOneShotBundle(NVM::FlashMemory::FlashChip* chip, const ChipDieKey& key)
	{
		auto it = preparedOneShotBundles.find(key);
		if (it == preparedOneShotBundles.end()) {
			return false;
		}

		if (!oneShotDieAvailable(chip, key.DieID)) {
			return false;
		}

		// Move out and erase before sending.  SendCommandToChip runs the whole
		// command-issue path and broadcasts signals from it, which can re-enter
		// the scheduler; if the map entry were still present, that re-entry would
		// find this bundle and send it a second time.  Erasing first makes the
		// bundle unreachable for the duration of its own send, which is the same
		// invocation-owned discipline the N-35 fix established for dispatch_slots.
		std::list<NVMTransactionFlash*> bundle;
		bundle.swap(it->second.Transactions);
		preparedOneShotBundles.erase(it);
		preparedOneShotIssues++;

		_NVMController->SendCommandToChip(bundle);
		return true;
	}

	// ---------------------------------------------------------------------------
	// dispatchOneShotForChip
	//
	// Multiplane-aware dispatch of one-shot wordline bundles for a given chip.
	// Mirrors the baseline multiplane grouping: iterates over dies, collects
	// ready bundles from different planes with the same WordlineID, flattens
	// them into one dispatch list, and sends a single command to the PHY.
	//
	// A bundle is "ready" if it is full (>= oneShotBundleSize) OR its deadline
	// has expired OR forcePartial is true.
	//
	// Partial bundles trigger FTL-level sealing via BlockManager.
	// ---------------------------------------------------------------------------
	bool TSUBase::dispatchOneShotForChip(NVM::FlashMemory::FlashChip* chip, WordlineBufferKey* key, bool forcePartial)
	{
		if (chip == nullptr) {
			return false;
		}

		/* N-45.  A bundle prepared by an earlier invocation is already sealed and
		 * owns its die; fresh work must not overtake it.  Offer every held bundle
		 * on this chip before anything else, including before the deadline gate
		 * below -- a held bundle has no deadline left to wait for, it is waiting
		 * only on the die.  Checked ahead of selection so that "prepared before
		 * fresh" is a property of the entry point rather than of one caller. */
		if (!preparedOneShotBundles.empty()) {
			for (unsigned int d = 0; d < die_no_per_chip; d++) {
				ChipDieKey heldKey = { chip->ChannelID, chip->ChipID,
					static_cast<flash_die_ID_type>(d) };
				if (issuePreparedOneShotBundle(chip, heldKey)) {
					return true;
				}
			}
		}

		if (key != nullptr)
		{
			if (wordlineDeadlines.find(*key) == wordlineDeadlines.end() || wordlineDeadlines.find(*key)->second > Simulator->Time()) {
				return false;
			}
		}

		flash_channel_ID_type channelID = chip->ChannelID;
		flash_chip_ID_type chipID = chip->ChipID;

		struct CandidateBundle {
			WordlineBufferKey key;
			unsigned int count;
			bool partial;
		};

		// Two-pass strategy:
		//   Pass 0 -- dispatch only FULL wordline bundles (proactive, no wasted pages)
		//   Pass 1 -- dispatch expired / forced-partial bundles (timeout driven)
		// This guarantees that a full wordline is always preferred over an
		// incomplete one, across all dies on this chip.
		// Uses wordlineKeysByChipDie index to iterate only entries for this chip+die.
		for (int pass = 0; pass < 2; pass++) {
			for (unsigned int d = 0; d < die_no_per_chip; d++) {
				flash_die_ID_type dieID = static_cast<flash_die_ID_type>(d);
				ChipDieKey cdk = { channelID, chipID, dieID };

				/* N-45.  This die still holds a prepared bundle -- the loop above
				 * offered it and the die was not free.  Selecting fresh work for
				 * this die now would both overtake the prepared bundle and create
				 * a second one for the same die.  Leave the die alone; the next
				 * chip-idle or channel-idle signal will retry it. */
				if (preparedOneShotBundles.find(cdk) != preparedOneShotBundles.end())
					continue;

				auto indexIt = wordlineKeysByChipDie.find(cdk);
				if (indexIt == wordlineKeysByChipDie.end())
					continue;

				std::vector<CandidateBundle> candidates;

				for (const WordlineBufferKey& entryKey : indexIt->second) {
					auto bufIt = wordlineWriteBuffers.find(entryKey);
					if (bufIt == wordlineWriteBuffers.end())
						continue;

					const unsigned int effectiveBundleSize = EffectiveOneShotBundleSize(entryKey);
					bool isFull = bufIt->second.size() >= effectiveBundleSize;

					if (pass == 0) {
						if (!isFull)
							continue;
					} else {
						if (isFull)
							continue;
						bool isExpired = (wordlineDeadlines.count(entryKey) > 0)
							&& (wordlineDeadlines[entryKey] <= Simulator->Time());
						if (!forcePartial && !isExpired)
							continue;
					}

					unsigned int cnt = isFull
						? effectiveBundleSize
						: static_cast<unsigned int>(bufIt->second.size());
					candidates.push_back({ entryKey, cnt, !isFull });
				}

				if (candidates.empty())
					continue;

				// Multiplane grouping: same wordline ID, different planes, SAME
				// block density mode. Two blocks on different planes of the
				// same die can land on the same physical WordlineID index
				// (PhysicalWordlineDivisor() is the device's fixed native-
				// technology divisor, independent of any one block's current
				// density) while one is PSLC and the other is native -- a real
				// multi-plane program command cannot mix a 1-bit-per-cell PSLC
				// page with the device's native multi-bit program voltage/
				// timing in one command. NVMPHYONFINVDDR2's dispatch stamps
				// ONE shared Mode onto the whole command from whichever
				// transaction happens to be last in transaction_list
				// (dieBKE->ActiveCommand->Mode = (*it)->Mode, overwritten per
				// transaction), so an ungated mixed group would silently apply
				// one density's timing to the other's pages. Filtered by
				// density here, before selection, rather than downstream --
				// grouping is the only point that ever proposes mixing them.
				auto blockModeOf = [this](const WordlineBufferKey& key) {
					NVM::FlashMemory::PhysicalPageAddress addr;
					addr.ChannelID = key.ChannelID;
					addr.ChipID = key.ChipID;
					addr.DieID = key.DieID;
					addr.PlaneID = key.PlaneID;
					return ftl->BlockManager->GetPlaneBookkeepingEntry(addr)->Blocks[key.BlockID].Mode;
				};

				unsigned int refWordlineID = candidates[0].key.WordlineID;
				BlockDensityMode refMode = blockModeOf(candidates[0].key);
				unsigned int planeVector = 0;
				std::vector<CandidateBundle> selected;

				for (std::size_t c = 0; c < candidates.size(); c++) {
					if (candidates[c].key.WordlineID != refWordlineID)
						continue;
					if (planeVector & (1u << candidates[c].key.PlaneID))
						continue;
					if (blockModeOf(candidates[c].key) != refMode)
						continue;

					planeVector |= (1u << candidates[c].key.PlaneID);
					selected.push_back(candidates[c]);
				}

				/* N-35.  Invocation-owned, for the reason spelled out in
				 * issueCommandToChip: SealOneShotWordline below can trigger garbage
				 * collection, which re-enters dispatch synchronously.  That nesting is
				 * intended and is left exactly as it was; what it must not do is
				 * touch the list this invocation is still assembling.
				 *
				 * perKeyTransactions parallels `selected`: perKeyTransactions[s] is
				 * exactly the transactions pushed into dispatch_slots for
				 * selected[s].key, in the order pushed. Needed below so that sealing
				 * and the ownership check after it each use the entry actually tied
				 * to the key being processed, not an arbitrary one. */
				std::list<NVMTransactionFlash*> dispatch_slots;
				std::vector<std::vector<NVMTransactionFlashWR*>> perKeyTransactions(selected.size());
				for (std::size_t s = 0; s < selected.size(); s++) {
					std::vector<BufferedWriteEntry>& entries = wordlineWriteBuffers[selected[s].key];
					for (unsigned int i = 0; i < selected[s].count && i < entries.size(); i++) {
						NVMTransactionFlashWR* tr = entries[i].Transaction;
						tr->IsOneShotProgram = true;
						tr->OneShotProgramBundleSize = selected[s].count;
						tr->suspendRequired = false;
						dispatch_slots.push_back(tr);
						perKeyTransactions[s].push_back(tr);
					}
				}

				if (dispatch_slots.empty())
					continue;

				// Remove dispatched entries; seal partial wordlines; update index
				std::vector<WordlineBufferKey> keysToRemoveFromIndex;
				for (std::size_t s = 0; s < selected.size(); s++) {
					WordlineBufferKey selKey = selected[s].key;
					unsigned int selCount = selected[s].count;
					bool selPartial = selected[s].partial;

					auto bufIt = wordlineWriteBuffers.find(selKey);
					if (bufIt == wordlineWriteBuffers.end()) {
						/* This key's entries are gone, but this invocation never
						 * erased them -- the only way that happens is a nested
						 * dispatch, re-entered through SealOneShotWordline earlier
						 * in THIS loop (N-35's own comment above documents that
						 * nesting), already claimed and independently dispatched
						 * them. They are no longer this invocation's to seal, hold,
						 * or send: drop its own references so dispatch_slots never
						 * holds or re-sends a transaction a nested call already owns.
						 * The transaction itself is untouched here -- still alive,
						 * progressing through the nested call's own path. */
						for (NVMTransactionFlashWR* tr : perKeyTransactions[s]) {
							dispatch_slots.remove(tr);
						}
						continue;
					}

					if (selCount >= bufIt->second.size()) {
						wordlineWriteBuffers.erase(bufIt);
						keysToRemoveFromIndex.push_back(selKey);
					} else {
						bufIt->second.erase(bufIt->second.begin(),
							bufIt->second.begin() + selCount);
					}
					/* Dispatched before its deadline: its own
					 * OneShotBufferExpirationEventType SimEvent, registered
					 * when this entry was first created, is still sitting in
					 * the event queue and will fire later. handleOneShotExpirationEvent
					 * recognizes it as obsolete once it does (see that
					 * function's own comment: it compares the event's own
					 * carried deadline against this map, not merely key
					 * presence) and no-ops. True cancellation (removing it
					 * from the event queue outright) was attempted and
					 * reverted: EventTree has no safe way to remove a single
					 * event from a node reentrantly, mid-walk, without risking
					 * corrupting a node the engine's own loop is still
					 * iterating -- confirmed reproducible as a crash. The
					 * remaining cost is that this stale event can still
					 * advance the engine's own reported Lifetime_Seconds if
					 * it ends up being the last event in the whole run; see
					 * docs/ONE_SHOT_EXPIRATION_LIFECYCLE.md. */
					wordlineDeadlines.erase(selKey);

					if (selPartial && selCount > 0) {
						/* The transaction belonging to THIS key, not dispatch_slots'
						 * overall last element -- selected[s] need not be the last
						 * key in a multiplane bundle, and sealing with an unrelated
						 * key's transaction both seals the wrong wordline bookkeeping
						 * and can trigger SealOneShotWordline's reentrant GC path
						 * before this key's own entries (above) have been removed,
						 * which is what let a nested dispatch claim them. */
						NVMTransactionFlashWR* sealTr = perKeyTransactions[s].back();
						ftl->BlockManager->SealOneShotWordline(sealTr, EffectiveOneShotBundleSize(sealTr));
					}
				}
				for (const WordlineBufferKey& k : keysToRemoveFromIndex) {
					std::vector<WordlineBufferKey>& keyVec = indexIt->second;
					keyVec.erase(std::remove(keyVec.begin(), keyVec.end(), k), keyVec.end());
				}
				if (indexIt != wordlineKeysByChipDie.end() && indexIt->second.empty())
					wordlineKeysByChipDie.erase(indexIt);

				/* Every key whose entries a nested dispatch already claimed had its
				 * transactions dropped from dispatch_slots above. If that was all of
				 * them, there is nothing left for this invocation to hold or send --
				 * the nested call already took it to completion independently. */
				if (dispatch_slots.empty())
					return true;

				/* N-45.  Everything above -- selection, stamping, buffer removal,
				 * sealing -- ran against a die that was free when this invocation
				 * started.  SealOneShotWordline may since have entered garbage
				 * collection and re-entered dispatch, and that nested dispatch may
				 * have taken this die.  Re-ask before issuing; if the die is gone,
				 * hold the bundle exactly as sealed rather than sending a command
				 * the PHY will reject. */
				if (!oneShotDieAvailable(chip, dieID)) {
					holdPreparedOneShotBundle(cdk, dispatch_slots);
					return true;
				}

				_NVMController->SendCommandToChip(dispatch_slots);
				return true;
			}
		}

		return false;
	}

	void TSUBase::handleOneShotExpirationEvent(MQSimEngine::SimEvent* event)
	{
		OneShotExpirationEventParams* params = (OneShotExpirationEventParams*)event->Parameters;
		WordlineBufferKey key = params->Key;
		sim_time_type expectedDeadline = params->ExpectedDeadline;
		delete params;

		/* Obsolete if either: the bundle this event was guarding was already
		 * dispatched before its deadline (wordlineDeadlines no longer has
		 * this key at all -- the ordinary, expected case), OR a NEW episode
		 * for this same key has since registered its own, different deadline
		 * (wordlineDeadlines has the key, but not with the deadline THIS
		 * event was created for) -- confirmed reachable, not hypothetical: a
		 * wordline buffer can be dispatched and a fresh one started for the
		 * same key before this event's own original deadline arrives.
		 * Comparing the deadline, not merely key presence, is what tells
		 * these two episodes apart -- a bare key, as this handler used
		 * before, cannot: it would wrongly treat this stale event as still
		 * valid for the NEW episode and force an early dispatch attempt for
		 * it. */
		auto deadlineIt = wordlineDeadlines.find(key);
		if (deadlineIt == wordlineDeadlines.end() || deadlineIt->second != expectedDeadline) {
			return;
		}

		NVM::FlashMemory::FlashChip* chip = _NVMController->GetChip(key.ChannelID, key.ChipID);
		ChipStatus chipStatus = _NVMController->GetChipStatus(chip);
		BusChannelStatus channelStatus = _NVMController->GetChannelStatus(key.ChannelID);

		if (chipStatus == ChipStatus::IDLE && channelStatus == BusChannelStatus::IDLE) {
			dispatchOneShotForChip(chip, &key, false);
		}
	}
}
