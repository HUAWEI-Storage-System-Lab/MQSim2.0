#include "FlashBlockManagerBase.h"
#include "DeviceParameterSet.h"
#include <climits>


namespace SSD_Components
{
	FlashBlockManagerBase::FlashBlockManagerBase(
            GCAndWLUnitBase* gc_and_wl_unit,
            unsigned int max_allowed_block_erase_count,
            unsigned int channel_count,
            unsigned int chipsPerChannel,
            unsigned int die_no_per_chip,
            unsigned int plane_no_per_die,
            unsigned int block_no_per_plane,
            unsigned int page_no_per_block,
			BlockAllocationSchemeType type,
            Flash_Technology_Type flash_technology,
            bool pslc_enabled,
            unsigned int pslc_reservation_percent,
            unsigned int pslc_fold_high_watermark_percent,
            unsigned int pslc_fold_low_watermark_percent,
            unsigned int pslc_foldback_reserve_blocks_per_plane,
            unsigned int pslc_max_erase_count)
            : type_(type),
              gc_and_wl_unit(gc_and_wl_unit),
              maxAllowedBlockEraseCount(max_allowed_block_erase_count),
              channelCount(channel_count),
              chipsPerChannel(chipsPerChannel),
              diesPerChip(die_no_per_chip),
              planesPerDie(plane_no_per_die),
              blocksPerPlane(block_no_per_plane),
              pagesPerBlock(page_no_per_block),
              flash_technology_(flash_technology),
              pslc_enabled_(pslc_enabled),
              pslc_reservation_percent_(pslc_reservation_percent),
              pslc_fold_high_watermark_percent_(pslc_fold_high_watermark_percent),
              pslc_fold_low_watermark_percent_(pslc_fold_low_watermark_percent),
              pslc_foldback_reserve_blocks_per_plane_(pslc_foldback_reserve_blocks_per_plane),
              pslc_max_erase_count_(pslc_max_erase_count)
	{
	}

	void FlashBlockManagerBase::AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
	{
		(void)flashWriteTransaction;
		PRINT_ERROR("FlashBlockManagerBase::AllocateBlockPagePslcUserWrite: this block manager does not "
			"support pSLC allocation. This is a defensive backstop that should be structurally unreachable -- "
			"AddressMappingUnitPageLevel only calls this when PslcEnabled() is true, which is true only for "
			"FlashBlockManagerMultiStream.")
	}

	FlashBlockManagerBase::~FlashBlockManagerBase() 
	{
		for (unsigned int channel_id = 0; channel_id < channelCount; channel_id++) {
			for (unsigned int chip_id = 0; chip_id < chipsPerChannel; chip_id++) {
				for (unsigned int die_id = 0; die_id < diesPerChip; die_id++) {
					for (unsigned int plane_id = 0; plane_id < planesPerDie; plane_id++) {
						// The bitmaps go with the slots now: each one is a member that
						// releases its own storage, so there is nothing left to free here
						// block by block.
						delete[] plane_manager[channel_id][chip_id][die_id][plane_id].Blocks;
						delete[] plane_manager[channel_id][chip_id][die_id][plane_id].GC_wf;
						delete[] plane_manager[channel_id][chip_id][die_id][plane_id].Data_wf;
						delete[] plane_manager[channel_id][chip_id][die_id][plane_id].Translation_wf;
						// M2.4 Checkpoint 3 (Stage A).  Null whenever pSLC is disabled or
						// this manager never populated it (FDP/ZNS) -- delete[] on a null
						// pointer is a no-op, so no extra guard is needed here.
						delete[] plane_manager[channel_id][chip_id][die_id][plane_id].PSLC_Data_wf;
					}
					delete[] plane_manager[channel_id][chip_id][die_id];
				}
				delete[] plane_manager[channel_id][chip_id];
			}
			delete[] plane_manager[channel_id];
		}
		delete[] plane_manager;
	}

	void FlashBlockManagerBase::SetGCAndWLUnit(GCAndWLUnitBase* gcwl)
	{
		this->gc_and_wl_unit = gcwl;
	}

	void BlockPoolSlotType::Erase()
	{
		Current_page_write_index = 0;
		Invalid_page_count = 0;
		Erase_count++;
		// Every word of this block's own bitmap, however many that is.  The bound
		// used to be a process-wide variable that a device constructed since this
		// bitmap was allocated could have changed.
		for (uint64_t& word : Invalid_page_bitmap) {
			word = All_VALID_PAGE;
		}
		Stream_id = NO_STREAM;
		Holds_mapping_data = false;
		Erase_transaction = nullptr;
		reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
		reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
	}

	BlockPoolSlotType* PlaneBookKeepingType::getAFreeBlock(bool for_mapping_data)
	{
		BlockPoolSlotType* new_block = nullptr;
		new_block = (*Free_block_pool.begin()).second;//Assign a new write frontier block
		if (Free_block_pool.size() == 0) {
			PRINT_ERROR("Requesting a free block from an empty pool!")
		}
		Free_block_pool.erase(Free_block_pool.begin());
		new_block->Holds_mapping_data = for_mapping_data;
		Block_usage_history.push(new_block->BlockID);

		if (new_block->Current_page_write_index != 0)
		{
			PRINT_MESSAGE("Unexpected status for a newly allocated block. The Current_page_write_index is " << new_block->Current_page_write_index  << " instead of being equal to 0");
		}

		return new_block;
	}
	
	void PlaneBookKeepingType::checkBookkeepingCorrectness(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		if (Total_pages_count != Free_pages_count + Valid_pages_count + Invalid_pages_count) {
			PRINT_ERROR("Inconsistent status in the plane bookkeeping record!")
		}
		/* The plane's invalid count must agree with the sum of its blocks' own
		 * invalid counts, because a page is only ever invalidated through a
		 * primitive that moves both.  A plane-only invalidation leaves the page
		 * still marked valid in its block's bitmap, so garbage collection and the
		 * mapping barrier walk into a page that was never programmed; that was
		 * Q-07, where one-shot sealing booked its abandoned pages here and not in
		 * the block.  Compared against a running total rather than a scan: this
		 * runs on every page allocation. */
		if (Invalid_pages_count != Invalid_pages_count_in_blocks) {
			PRINT_ERROR("Plane " << "@" << plane_address.ChannelID << "@" << plane_address.ChipID << "@" << plane_address.DieID << "@" << plane_address.PlaneID
				<< " invalid page count " << Invalid_pages_count << " disagrees with the sum over its blocks " << Invalid_pages_count_in_blocks
				<< "! A page was invalidated in the plane record but not in the block that owns it.")
		}
		if (Free_pages_count == 0) {
			PRINT_ERROR("Plane " << "@" << plane_address.ChannelID << "@" << plane_address.ChipID << "@" << plane_address.DieID << "@" << plane_address.PlaneID << " pool size: " << getFreeBlockPoolSize() << " ran out of free pages! Bad resource management! It is not safe to continue simulation!");
		}
	}

	unsigned int PlaneBookKeepingType::getFreeBlockPoolSize()
	{
		return (unsigned int)Free_block_pool.size();
	}

	void PlaneBookKeepingType::addToFreeBlockPool(BlockPoolSlotType* block, bool consider_dynamic_wl)
	{
		if (consider_dynamic_wl) {
			std::pair<unsigned int, BlockPoolSlotType*> entry(block->Erase_count, block);
			Free_block_pool.insert(entry);
		} else {
			std::pair<unsigned int, BlockPoolSlotType*> entry(0, block);
			Free_block_pool.insert(entry);
		}
	}

	// M2.4 Checkpoint 3 (Stage A/C).  No wear-levelling ordering: this
	// checkpoint neither erases nor recycles a pSLC block (no fold-back), so
	// there is no erase-count history to sort by -- every entry is inserted at
	// key 0, matching the native pool's own "not sorted" convention.
	BlockPoolSlotType* PlaneBookKeepingType::getAFreePslcBlock()
	{
		if (PSLC_Free_block_pool.empty()) {
			return nullptr;
		}
		BlockPoolSlotType* new_block = (*PSLC_Free_block_pool.begin()).second;
		PSLC_Free_block_pool.erase(PSLC_Free_block_pool.begin());
		return new_block;
	}

	void PlaneBookKeepingType::addToPslcFreeBlockPool(BlockPoolSlotType* block)
	{
		std::pair<unsigned int, BlockPoolSlotType*> entry(0, block);
		PSLC_Free_block_pool.insert(entry);
	}

	unsigned int FlashBlockManagerBase::GetGlobalEraseCountSpread() const noexcept
	{
		unsigned long min_ec = ULONG_MAX;
		unsigned long max_ec = 0;
		for (unsigned int ch = 0; ch < channelCount; ++ch) {
			for (unsigned int chip = 0; chip < chipsPerChannel; ++chip) {
				for (unsigned int die = 0; die < diesPerChip; ++die) {
					for (unsigned int pl = 0; pl < planesPerDie; ++pl) {
						const PlaneBookKeepingType* plane_record = &plane_manager[ch][chip][die][pl];
						for (unsigned int bid = 0; bid < blocksPerPlane; ++bid) {
							const unsigned long ec = plane_record->Blocks[bid].Erase_count;
							if (ec < min_ec) min_ec = ec;
							if (ec > max_ec) max_ec = ec;
						}
					}
				}
			}
		}
		if (min_ec == ULONG_MAX) return 0;
		return static_cast<unsigned int>(max_ec - min_ec);
	}

	unsigned int FlashBlockManagerBase::GetMinMaxEraseDifference(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		unsigned int min_erased_block = 0;
		unsigned int max_erased_block = 0;
		PlaneBookKeepingType *plane_record = &plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];

		for (unsigned int i = 1; i < blocksPerPlane; i++) {
			if (plane_record->Blocks[i].Erase_count > plane_record->Blocks[max_erased_block].Erase_count) {
				max_erased_block = i;
			}
			if (plane_record->Blocks[i].Erase_count < plane_record->Blocks[min_erased_block].Erase_count) {
				min_erased_block = i;
			}
		}

		/* The spread is a difference of ERASE COUNTS, not of the block indices the
		 * loops above happen to carry.  Returning `max_erased_block - min_erased_block`
		 * answered "how far apart are these two blocks in the plane", which is not a
		 * wear quantity at all: without a wrap it is bounded by blocksPerPlane - 1,
		 * and when the most-erased block sits at a lower index than the least-erased
		 * one the unsigned subtraction wraps to a huge value that always clears the
		 * static wear-levelling threshold.  Both operands below are erase counts, and
		 * max is the maximum over exactly the blocks min is the minimum of, so this
		 * subtraction cannot go negative. */
		return plane_record->Blocks[max_erased_block].Erase_count
			- plane_record->Blocks[min_erased_block].Erase_count;
	}

	bool FlashBlockManagerBase::GetColdestEligibleBlockId(const NVM::FlashMemory::PhysicalPageAddress& plane_address,
		const std::function<bool(flash_block_ID_type)>& eligible, flash_block_ID_type& coldest_block_id)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];

		bool found = false;
		for (unsigned int i = 0; i < blocksPerPlane; i++) {
			/* Skipped before the comparison, so an ineligible block does not become the
			 * minimum and then have to be rejected -- which is what left static wear
			 * levelling selecting the same unusable block on every trigger. */
			if (eligible && !eligible((flash_block_ID_type)i)) {
				continue;
			}
			if (!found || plane_record->Blocks[i].Erase_count < plane_record->Blocks[coldest_block_id].Erase_count) {
				coldest_block_id = (flash_block_ID_type)i;
				found = true;
			}
		}

		return found;
	}

	flash_block_ID_type FlashBlockManagerBase::GetColdestBlockId(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		/* Unchanged contract: the coldest block of the plane, whatever state it is in,
		 * with ties going to the lowest block index.  Garbage collection's victim policy
		 * reads this and is not part of the wear-levelling repair.  Expressed through the
		 * filtered form with no predicate so there is one scan, not two: the empty
		 * predicate admits every block, the first one visited seeds the minimum, and the
		 * strict comparison that follows reproduces the original loop exactly. */
		flash_block_ID_type min_erased_block = 0;
		GetColdestEligibleBlockId(plane_address, nullptr, min_erased_block);
		return min_erased_block;
	}


	void FlashBlockManagerBase::AddErasedBlockToPool(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType* plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		BlockPoolSlotType* block = &(plane_record->Blocks[block_address.BlockID]);
		plane_record->Free_pages_count += block->Invalid_page_count;
		plane_record->Invalid_pages_count -= block->Invalid_page_count;
		plane_record->Invalid_pages_count_in_blocks -= block->Invalid_page_count;

		/* M2.5 Checkpoint 4 (Stage 3/6).  Read BEFORE Erase() clears it: the
		 * native destination-block reservation this block's fold-back episode
		 * (if any) committed is released back to the plane the instant its
		 * victim is erased -- the same point native GC releases
		 * Ongoing_erase_operations for its own episodes. A native block erased
		 * by ordinary GC always reads 0 here, so this is a no-op for every
		 * pre-Checkpoint-4 code path. */
		const bool was_pslc = (block->Mode == BlockDensityMode::PSLC);
		if (was_pslc && block->FoldbackReservedBlocks > 0) {
			if (plane_record->FoldbackBlocksReserved >= block->FoldbackReservedBlocks) {
				plane_record->FoldbackBlocksReserved -= block->FoldbackReservedBlocks;
			} else {
				plane_record->FoldbackBlocksReserved = 0;
			}
		}

		// One fewer block at the old erase count, one more at the new, in this
		// device's own histogram.  It used to be a class-static array shared by
		// every FTL in the process.
		const unsigned int erase_count_before = block->Erase_count;
		block->Erase();

		if (erase_histogram_ != nullptr) {
			erase_histogram_->RecordBlockErased(block_address.ChannelID, block_address.ChipID,
				block_address.DieID, block_address.PlaneID, erase_count_before, block->Erase_count);
		}
		/* M2.5 Checkpoint 4 (Stage 6).  A PSLC-mode block returns to the PSLC
		 * pool, never the native one -- "No native/pSLC pool mixing", and the
		 * structural half of "pSLC mode preserved on reuse" (Erase() itself,
		 * confirmed in the Checkpoint 2 audit, never touches Mode, so the block
		 * is still PSLC the moment it is handed back here). No wear-levelling
		 * ordering for the pSLC pool: fold-back does not reclaim by erase count,
		 * so addToPslcFreeBlockPool's own unsorted convention applies
		 * unconditionally. A block erased by native GC/WL (was_pslc == false)
		 * takes the unchanged native path, byte-identical to before this
		 * checkpoint. */
		/* M5 Phase 3A (pSLC endurance enforcement).  pSLC_Max_Erase_Count is a
		 * mandatory, validated-positive field whenever pSLC is enabled (see
		 * DeviceParameterSet's own config-time check), so was_pslc==true
		 * implies a real ceiling is configured -- no separate "is pSLC
		 * enabled" guard is needed here. A block that reaches it is retired:
		 * never returned to PSLC_Free_block_pool, so it is never acquired as
		 * a write frontier or selected as a fold-back victim again (both
		 * paths only ever draw from that pool). This changes NEITHER
		 * host-visible logical capacity (computed once from native blocks
		 * only, never from pSLC pool membership) NOR any native allocation
		 * path -- the sole effect is that this plane's pSLC pool has one
		 * fewer block to draw from, which the already-qualified native-
		 * bypass-when-pSLC-is-full behavior already handles correctly. */
		/* pslc_max_erase_count_ == 0 means "no ceiling configured" (the
		 * default for every construction path that predates this feature,
		 * including every unit-test rig that builds a block manager
		 * directly without threading this parameter) -- it must NOT be
		 * read as "retire on the very first erase", which an unguarded
		 * `>= 0` comparison on an unsigned counter would always satisfy.
		 * A real pSLC-enabled production device always has this validated
		 * positive before construction (DeviceParameterSet's own mandatory-
		 * field check), so the guard is never reached there. */
		if (was_pslc && pslc_max_erase_count_ > 0 && block->Erase_count >= pslc_max_erase_count_) {
			pslc_blocks_retired_++;
		} else if (was_pslc) {
			plane_record->addToPslcFreeBlockPool(block);
		} else {
			const bool erase_sorted_pool =
				(gc_and_wl_unit != nullptr && gc_and_wl_unit->UseDynamicWearleveling())
				|| type_ == SSD_Components::BlockAllocationSchemeType::ZNS;
			plane_record->addToFreeBlockPool(block, erase_sorted_pool);
		}
		plane_record->checkBookkeepingCorrectness(block_address);
	}

	bool FlashBlockManagerBase::BlockHasOngoingGcWl(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		return plane_record->Blocks[block_address.BlockID].Has_ongoing_gc_wl;
	}
	
	bool FlashBlockManagerBase::CanExecuteGcWl(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		return (plane_record->Blocks[block_address.BlockID].Ongoing_user_program_count + plane_record->Blocks[block_address.BlockID].Ongoing_user_read_count == 0);
	}
	
	void FlashBlockManagerBase::GCWLStarted(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		plane_record->Blocks[block_address.BlockID].Has_ongoing_gc_wl = true;
	}
	
	void FlashBlockManagerBase::programTransactionIssued(const NVM::FlashMemory::PhysicalPageAddress& page_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Blocks[page_address.BlockID].Ongoing_user_program_count++;
	}
	
	void FlashBlockManagerBase::readTransactionIssued(const NVM::FlashMemory::PhysicalPageAddress& page_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Blocks[page_address.BlockID].Ongoing_user_read_count++;
	}

	void FlashBlockManagerBase::ProgramTransactionServiced(const NVM::FlashMemory::PhysicalPageAddress& page_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Blocks[page_address.BlockID].Ongoing_user_program_count--;
	}

	void FlashBlockManagerBase::ReadTransactionServiced(const NVM::FlashMemory::PhysicalPageAddress& page_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Blocks[page_address.BlockID].Ongoing_user_read_count--;
	}
	
	bool FlashBlockManagerBase::IsHavingOngoingProgram(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		return plane_record->Blocks[block_address.BlockID].Ongoing_user_program_count > 0;
	}

	void FlashBlockManagerBase::GCWLFinished(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID];
		plane_record->Blocks[block_address.BlockID].Has_ongoing_gc_wl = false;
	}
	
	bool FlashBlockManagerBase::IsPageValid(BlockPoolSlotType* block, flash_page_ID_type page_id)
	{
		if ((block->Invalid_page_bitmap[page_id / 64] & (((uint64_t)1) << (page_id % 64))) == 0) {
			return true;
		}
		return false;
	}
}
