
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "FlashBlockManagerMultiStream.h"
#include "Stats.h"

namespace SSD_Components
{
	FlashBlockManagerMultiStream::FlashBlockManagerMultiStream(
            GCAndWLUnitBase* gc_and_wl_unit,
            unsigned int max_allowed_block_erase_count,
            unsigned int total_concurrent_streams_no,
            unsigned int channel_count,
            unsigned int chipsPerChannel,
            unsigned int die_no_per_chip,
            unsigned int plane_no_per_die,
            unsigned int block_no_per_plane,
            unsigned int page_no_per_block,
            Flash_Technology_Type flash_technology,
            bool pslc_enabled,
            unsigned int pslc_reservation_percent,
            unsigned int pslc_fold_high_watermark_percent,
            unsigned int pslc_fold_low_watermark_percent,
            unsigned int pslc_foldback_reserve_blocks_per_plane,
            unsigned int pslc_max_erase_count)
            : FlashBlockManagerBase(
                    gc_and_wl_unit,
                    max_allowed_block_erase_count,
                    channel_count,
                    chipsPerChannel,
                    die_no_per_chip,
                    plane_no_per_die,
                    block_no_per_plane,
                    page_no_per_block,
					BlockAllocationSchemeType::MultiStream,
					flash_technology,
					pslc_enabled,
					pslc_reservation_percent,
					pslc_fold_high_watermark_percent,
					pslc_fold_low_watermark_percent,
					pslc_foldback_reserve_blocks_per_plane,
					pslc_max_erase_count),
              totalConcurrentStreamsNo_(total_concurrent_streams_no)
	{
        initializeBookkeepingData();
		PRINT_MESSAGE("Multistream block manager is enabled");
	}

	FlashBlockManagerMultiStream::~FlashBlockManagerMultiStream()
	{
	}

    void FlashBlockManagerMultiStream::initializeBookkeepingData()
    {
        /* M2.4 Checkpoint 3 (Stage A).  The SAME reservation count
         * DeviceParameterSet::ValidateAndAbortOnError already proved feasible
         * (PslcCapacity::ReservedBlocksPerPlane, called with the identical
         * blockNoPerPlane/reservationPercent), recomputed here rather than
         * passed in, so runtime partitioning can never silently diverge from
         * what was validated. Identical for every plane by construction
         * (D3's "distributed over dies using whole blocks" -- the same whole
         * count applied uniformly to every channel/chip/die/plane), computed
         * once rather than per-plane. Zero whenever pSLC is disabled, which
         * reproduces the pre-Checkpoint-3 partitioning (every block native)
         * exactly -- this is the "do not dynamically resize" pool: fixed at
         * construction, never recomputed afterward. */
        const unsigned int reservedBlocksPerPlane = pslc_enabled_
            ? SSD_Components::PslcCapacity::ReservedBlocksPerPlane(blocksPerPlane, pslc_reservation_percent_)
            : 0;
        pslc_reserved_blocks_per_plane_ = reservedBlocksPerPlane;

        plane_manager = new PlaneBookKeepingType***[channelCount];
        for (unsigned int channelID = 0; channelID < channelCount; channelID++) {
            plane_manager[channelID] = new PlaneBookKeepingType**[chipsPerChannel];
            for (unsigned int chipID = 0; chipID < chipsPerChannel; chipID++) {
                plane_manager[channelID][chipID] = new PlaneBookKeepingType*[diesPerChip];
                for (unsigned int dieID = 0; dieID < diesPerChip; dieID++) {
                    plane_manager[channelID][chipID][dieID] = new PlaneBookKeepingType[planesPerDie];

                    //Initialize plane book keeping data structure
                    for (unsigned int planeID = 0; planeID < planesPerDie; planeID++) {
                        plane_manager[channelID][chipID][dieID][planeID].Total_pages_count = blocksPerPlane * pagesPerBlock;
                        plane_manager[channelID][chipID][dieID][planeID].Free_pages_count = blocksPerPlane * pagesPerBlock;
                        plane_manager[channelID][chipID][dieID][planeID].Valid_pages_count = 0;
                        plane_manager[channelID][chipID][dieID][planeID].Invalid_pages_count = 0;
                        plane_manager[channelID][chipID][dieID][planeID].Ongoing_erase_operations.clear();
                        plane_manager[channelID][chipID][dieID][planeID].Blocks = new BlockPoolSlotType[blocksPerPlane];

                        //Initialize block pool for plane
                        for (unsigned int blockID = 0; blockID < blocksPerPlane; blockID++) {
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].BlockID = blockID;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Current_page_write_index = 0;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Current_status = Block_Service_Status::IDLE;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Invalid_page_count = 0;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Erase_count = 0;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Holds_mapping_data = false;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Has_ongoing_gc_wl = false;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Erase_transaction = nullptr;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Ongoing_user_program_count = 0;
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Ongoing_user_read_count = 0;
                            // This block's own bitmap, sized from this manager's geometry and
                            // carrying that extent with it from here on.
                            plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Invalid_page_bitmap
                                .assign(PageVectorSizeFor(pagesPerBlock), All_VALID_PAGE);
                            /* M2.4 Checkpoint 3 (Stage A).  The LAST
                             * reservedBlocksPerPlane block IDs on every plane are
                             * carved out as PSLC, fixed at construction: physical
                             * block IDs are never renumbered (Stage A's own
                             * requirement), and reserving the high end rather
                             * than the low end leaves the native frontiers'
                             * initial low-to-high draw order (below) completely
                             * undisturbed whenever pSLC is disabled (reservedBlocksPerPlane==0,
                             * so this branch is never taken and behavior is
                             * byte-identical to before this checkpoint). */
                            if (reservedBlocksPerPlane > 0 && blockID >= blocksPerPlane - reservedBlocksPerPlane) {
                                plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Mode = BlockDensityMode::PSLC;
                                plane_manager[channelID][chipID][dieID][planeID].addToPslcFreeBlockPool(&plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID]);
                            } else {
                                plane_manager[channelID][chipID][dieID][planeID].addToFreeBlockPool(&plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID], false);
                            }
                        }
                        plane_manager[channelID][chipID][dieID][planeID].AllocationGroupCount = totalConcurrentStreamsNo_;
                        plane_manager[channelID][chipID][dieID][planeID].Data_wf = new BlockPoolSlotType*[totalConcurrentStreamsNo_];
                        plane_manager[channelID][chipID][dieID][planeID].Translation_wf = new BlockPoolSlotType*[totalConcurrentStreamsNo_];
                        plane_manager[channelID][chipID][dieID][planeID].GC_wf = new BlockPoolSlotType*[totalConcurrentStreamsNo_];
                        for (unsigned int stream_cntr = 0; stream_cntr < totalConcurrentStreamsNo_; stream_cntr++) {
                            plane_manager[channelID][chipID][dieID][planeID].Data_wf[stream_cntr] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(false);
							plane_manager[channelID][chipID][dieID][planeID].Data_wf[stream_cntr]->Stream_id = stream_cntr;
                            plane_manager[channelID][chipID][dieID][planeID].Translation_wf[stream_cntr] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(true);
							plane_manager[channelID][chipID][dieID][planeID].Translation_wf[stream_cntr]->Stream_id = stream_cntr;
                            plane_manager[channelID][chipID][dieID][planeID].GC_wf[stream_cntr] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(false);
							plane_manager[channelID][chipID][dieID][planeID].GC_wf[stream_cntr]->Stream_id = stream_cntr;
                        }

                        /* M2.4 Checkpoint 3 (Stage A/B).  One pSLC write frontier
                         * per stream, mirroring Data_wf exactly -- deliberately
                         * NOT a single frontier shared across streams: a block's
                         * Stream_id is read back during GC relocation
                         * (AddressMappingUnitPageLevel.cpp's domains[block->Stream_id])
                         * to resolve which stream's address-mapping domain owns a
                         * valid page found on it, so the existing "one block, one
                         * stream for its entire frontier lifetime" invariant that
                         * guarantee depends on must be preserved for pSLC blocks
                         * too. If there are more concurrent streams than reserved
                         * pSLC blocks, the streams beyond the reserved count
                         * simply never get a pSLC frontier (PSLC_Data_wf[s] stays
                         * null) -- PslcAdmissionOpen() then correctly reports
                         * admission closed for them from the start, and their
                         * writes always take the unchanged native path. Left
                         * entirely null (not allocated) when pSLC is disabled. */
                        if (reservedBlocksPerPlane > 0) {
                            plane_manager[channelID][chipID][dieID][planeID].PSLC_Data_wf = new BlockPoolSlotType*[totalConcurrentStreamsNo_];
                            for (unsigned int stream_cntr = 0; stream_cntr < totalConcurrentStreamsNo_; stream_cntr++) {
                                BlockPoolSlotType* pslc_block = plane_manager[channelID][chipID][dieID][planeID].getAFreePslcBlock();
                                if (pslc_block != nullptr) {
                                    pslc_block->Stream_id = stream_cntr;
                                }
                                plane_manager[channelID][chipID][dieID][planeID].PSLC_Data_wf[stream_cntr] = pslc_block;
                            }
                        }
                    }
                }
            }
        }
    }

	/* N-61.  Mirrors the rollover condition in the allocator below: this read takes
	 * `Current_page_write_index` and the frontier rolls when that reaches
	 * `pagesPerBlock`, so the read forces a rollover exactly when it is taking the
	 * last page. */
	bool FlashBlockManagerMultiStream::NonexistingUserReadWouldConsumeFreeBlock(NVMTransactionFlashRD* readTransaction)
	{
		const auto& page_address = readTransaction->address;
		const PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];

		return plane_record->Data_wf[readTransaction->Stream_id]->Current_page_write_index + 1 == pagesPerBlock;
	}

	void FlashBlockManagerMultiStream::AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction)
	{
		auto stream_id = readTransaction->Stream_id;
		auto page_address = readTransaction->address;

		PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;
		page_address.BlockID = plane_record->Data_wf[stream_id]->BlockID;
		page_address.PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;
		/* N-54.  The page just taken from the frontier IS the page that represents
		 * this LPA, so publish it: the caller maps from this address, stamps the
		 * page's metadata with it, and retires the reservation taken just below
		 * against it.  It used to die here as a local, and
		 * `onlineCreateEntryForReads` mapped from its own stale address instead.
		 * `FlashBlockManagerZNS` has always published its allocation this way. */
		readTransaction->address = page_address;
		programTransactionIssued(page_address);

		//The current write frontier block is written to the end
		if (plane_record->Data_wf[stream_id]->Current_page_write_index == pagesPerBlock) {
			//Assign a new write frontier block
			plane_record->Data_wf[stream_id] = plane_record->getAFreeBlock(false);
			plane_record->Data_wf[stream_id]->Stream_id = stream_id;
			gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), page_address);
		}

		plane_record->checkBookkeepingCorrectness(page_address);
	}

	void FlashBlockManagerMultiStream::AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;		
		flashWriteTransaction->address.BlockID = plane_record->Data_wf[flashWriteTransaction->Stream_id]->BlockID;
		flashWriteTransaction->address.PageID = plane_record->Data_wf[flashWriteTransaction->Stream_id]->Current_page_write_index++;
		programTransactionIssued(flashWriteTransaction->address);

		//The current write frontier block is written to the end
		if(plane_record->Data_wf[flashWriteTransaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
			//Assign a new write frontier block
			plane_record->Data_wf[flashWriteTransaction->Stream_id] = plane_record->getAFreeBlock(false);
			plane_record->Data_wf[flashWriteTransaction->Stream_id]->Stream_id = flashWriteTransaction->Stream_id;
			gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), flashWriteTransaction->address);
		}

		/* M2.5 Checkpoint 4 (Stage 7/8).  This write reached the NATIVE
		 * allocator either because pSLC is disabled (pslc_enabled_ guards
		 * that case out below) or because PslcAdmissionOpen was false --
		 * which includes the hysteresis-closed state, not only true
		 * exhaustion. While admission stays closed, EVERY further write on
		 * this plane takes this native path, never
		 * AllocateBlockPagePslcUserWrite -- so if fold-back's only trigger
		 * were there, nothing would ever ask it to run again once admission
		 * closed, and the pool could never drain or reopen ("background
		 * fold-back receives fair scheduling opportunities" / "a full pSLC
		 * pool can recover under a feasible sustained workload", Stage 8).
		 * Checking here too closes that gap: fold-back gets a chance on
		 * every write to this plane regardless of which allocator serviced
		 * it. */
		if (pslc_enabled_) {
			gc_and_wl_unit->CheckFoldbackRequired(flashWriteTransaction->address);
		}

		plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
	}

	/* M2.4 Checkpoint 3 (Stage B).  The pSLC counterpart of
	 * AllocateBlockPageUserWrite above, drawing from PSLC_Data_wf/
	 * PSLC_Free_block_pool instead of Data_wf/Free_block_pool -- structurally
	 * the same shape, so a reviewer comparing the two sees exactly what
	 * differs. The caller (AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite)
	 * is required to have already confirmed PslcAdmissionOpen() for this
	 * plane/stream before calling this; it is never reached otherwise. */
	void FlashBlockManagerMultiStream::AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];

		/* M2.5 Checkpoint 4 (Stage 7).  A null frontier is no longer necessarily
		 * permanent: fold-back may since have erased a victim and returned a
		 * fresh block to PSLC_Free_block_pool. The caller (allocatePageInPlane
		 * ForUserWrite) only reaches here after PslcAdmissionOpen confirmed a
		 * block IS now available for this exact case, so getAFreePslcBlock()
		 * returning null here would mean the two have disagreed -- a defect,
		 * not an expected runtime condition. */
		if (plane_record->PSLC_Data_wf[flashWriteTransaction->Stream_id] == nullptr) {
			BlockPoolSlotType* reopened = plane_record->getAFreePslcBlock();
			if (reopened == nullptr) {
				PRINT_ERROR("FlashBlockManagerMultiStream::AllocateBlockPagePslcUserWrite: PslcAdmissionOpen "
					"reported a free pSLC block was available, but none could be drawn. Admission and pool "
					"state have disagreed.")
			}
			reopened->Stream_id = flashWriteTransaction->Stream_id;
			plane_record->PSLC_Data_wf[flashWriteTransaction->Stream_id] = reopened;
		}
		BlockPoolSlotType* block = plane_record->PSLC_Data_wf[flashWriteTransaction->Stream_id];

		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;
		// M2.5 Checkpoint 4 (Stage 7/9).  The pSLC-specific occupancy counter,
		// kept separate from the device-wide Valid_pages_count above (which is
		// not mode-aware -- see the Checkpoint 2 report's documented boundary).
		plane_record->PSLC_Valid_pages_count++;
		flashWriteTransaction->address.BlockID = block->BlockID;
		// §2.2a's stride, not a 1:1 mapping: the Nth logical write on a PSLC
		// block lands at physical page N*bits_per_cell.
		flashWriteTransaction->address.PageID = SSD_Components::PslcCapacity::PhysicalPageIdForLogicalWrite(
			block->Current_page_write_index, BlockDensityMode::PSLC, flash_technology_);
		// The one production write of Mode=PSLC onto a real, live transaction:
		// resolved once here at allocation, carried unchanged through dispatch
		// (NVMPHYONFINVDDR2.cpp's ActiveCommand->Mode = (*it)->Mode), exactly
		// the pattern IsOneShotProgram/OneShotProgramBundleSize already
		// established. This is what makes GetCommandExecutionLatencyForMode and
		// EffectiveOneShotBundleSize select real PSLC behaviour (D5's mandatory
		// explicit latencies; one bit-plane per wordline, never native one-shot
		// bundling) for a genuinely live write for the first time.
		flashWriteTransaction->Mode = BlockDensityMode::PSLC;
		block->Current_page_write_index++;
		programTransactionIssued(flashWriteTransaction->address);

		const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(flash_technology_);
		const unsigned int effective_cap = pagesPerBlock / bits;
		if (block->Current_page_write_index == effective_cap) {
			BlockPoolSlotType* replacement = plane_record->getAFreePslcBlock();
			if (replacement != nullptr) {
				replacement->Stream_id = flashWriteTransaction->Stream_id;
			}
			// Stage C/7: no replacement means admission is closed for this
			// plane/stream for now -- fold-back (Checkpoint 4) may still free a
			// block later and PslcAdmissionOpen/this function's own reopening
			// logic above will pick it up on the next write. Deliberately NOT
			// calling gc_and_wl_unit->CheckGcRequired here (Stage D): a pSLC
			// frontier rollover is not a native-pool event, and the native GC
			// threshold must never be driven by pSLC occupancy.
			plane_record->PSLC_Data_wf[flashWriteTransaction->Stream_id] = replacement;
		}

		/* M2.5 Checkpoint 4 (Stage 7).  Checked on EVERY pSLC write, not only at
		 * frontier rollover: occupancy is a PAGE-granular quantity, and the
		 * high watermark must close admission at the page it is crossed, not
		 * up to one whole block late. gc_and_wl_unit is never null here --
		 * PslcEnabled() (which gated the caller's routing decision) is only
		 * ever true once this manager has been constructed with a real GC/WL
		 * unit (StorageSubsystemBuilder.cpp wires both from the same
		 * pSLC_Enabled branch). */
		gc_and_wl_unit->CheckFoldbackRequired(flashWriteTransaction->address);

		plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
	}

	void FlashBlockManagerMultiStream::AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress&)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;		
		flashWriteTransaction->address.BlockID = plane_record->GC_wf[flashWriteTransaction->Stream_id]->BlockID;
		flashWriteTransaction->address.PageID = plane_record->GC_wf[flashWriteTransaction->Stream_id]->Current_page_write_index++;
		/* A GC copy is a program in flight on this block too: CanExecuteGcWl must see it,
		 * or this block, once full, is picked while its last programs are still queued and
		 * their pages carry no LPA yet. Decremented on the GC write's completion.
		 * Ported from commit baad989917a0. */
		programTransactionIssued(flashWriteTransaction->address);
		
		//The current write frontier block is written to the end
		if (plane_record->GC_wf[flashWriteTransaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
			//Assign a new write frontier block
			plane_record->GC_wf[flashWriteTransaction->Stream_id] = plane_record->getAFreeBlock(false);
			plane_record->GC_wf[flashWriteTransaction->Stream_id]->Stream_id = flashWriteTransaction->Stream_id;
			gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), flashWriteTransaction->address);
		}
		plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
	}
	
	void FlashBlockManagerMultiStream::AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type stream_id, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType&)
	{
		if(page_addresses.size() > pagesPerBlock) {
			PRINT_ERROR("Error while precondition a physical block: the size of the address list is larger than the pages_no_per_block!")
		}
			
		PlaneBookKeepingType *plane_record = &plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];
		if (plane_record->Data_wf[stream_id]->Current_page_write_index > 0) {
			PRINT_ERROR("Illegal operation: the AllocatePagesAndInvalidateRemainingPreconditioning function should be executed for an erased block!")
		}

		//Assign physical addresses
		for (size_t i = 0; i < page_addresses.size(); i++) {
			plane_record->Valid_pages_count++;
			plane_record->Free_pages_count--;
			page_addresses[i].BlockID = plane_record->Data_wf[stream_id]->BlockID;
			page_addresses[i].PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;
			plane_record->checkBookkeepingCorrectness(page_addresses[i]);
		}

		//Invalidate the remaining pages in the block
		NVM::FlashMemory::PhysicalPageAddress target_address(plane_address);
		while (plane_record->Data_wf[stream_id]->Current_page_write_index < pagesPerBlock) {
			target_address.BlockID = plane_record->Data_wf[stream_id]->BlockID;
			target_address.PageID = plane_record->Data_wf[stream_id]->Current_page_write_index++;
			InvalidatePageInPreconditioning(target_address);
			plane_record->checkBookkeepingCorrectness(plane_address);
		}

		//Update the write frontier
		plane_record->Data_wf[stream_id] = plane_record->getAFreeBlock(false);
		plane_record->Data_wf[stream_id]->Stream_id = stream_id;
	}

	void FlashBlockManagerMultiStream::AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc)
	{
		PlaneBookKeepingType *plane_record = &plane_manager[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID];
		plane_record->Valid_pages_count++;
		plane_record->Free_pages_count--;
		transaction->address.BlockID = plane_record->Translation_wf[transaction->Stream_id]->BlockID;
		transaction->address.PageID = plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index++;
		programTransactionIssued(transaction->address);

		//The current write frontier block for translation pages is written to the end
		if (plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
			//Assign a new write frontier block
			plane_record->Translation_wf[transaction->Stream_id] = plane_record->getAFreeBlock(true);
			plane_record->Translation_wf[transaction->Stream_id]->Stream_id = transaction->Stream_id;
			if (!is_for_gc) {
				gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
			}
		}
		plane_record->checkBookkeepingCorrectness(transaction->address);
	}

	void FlashBlockManagerMultiStream::SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int oneShotBundleSize)
	{
		if (oneShotBundleSize < 2) {
			return;
		}

		PlaneBookKeepingType* plane_record = &plane_manager[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID];

		unsigned int transactionWordLineId = transaction->address.PageID / oneShotBundleSize;
		unsigned int currentWordLineIndex = 0;
		unsigned int oldPageWriteIndex = 0;
		unsigned int newPageWriteIndex = 0;
		switch (transaction->source)
		{
		case Transaction_Source_Type::CACHE:
		case Transaction_Source_Type::USERIO:
			currentWordLineIndex = plane_record->Data_wf[transaction->Stream_id]->Current_page_write_index / oneShotBundleSize;
			if (transaction->address.BlockID != plane_record->Data_wf[transaction->Stream_id]->BlockID
				|| currentWordLineIndex != transactionWordLineId)
				return;

			oldPageWriteIndex = plane_record->Data_wf[transaction->Stream_id]->Current_page_write_index;
			newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
			InvalidateOneShotAbandonedPages(transaction->address, plane_record->Data_wf[transaction->Stream_id]->BlockID,
				oldPageWriteIndex, newPageWriteIndex);

			plane_record->Data_wf[transaction->Stream_id]->Current_page_write_index = newPageWriteIndex;
			//The current write frontier block for user data is written to the end, so take a
			//fresh one.  It must be taken as a DATA block: getAFreeBlock's argument sets
			//Holds_mapping_data on the block it hands back, and this frontier goes on to hold
			//user data.  Asking for a mapping block here marks a data block as a translation
			//block, and garbage collection later reads its data LPAs as MVPNs (N-51).
			if (plane_record->Data_wf[transaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
				plane_record->Data_wf[transaction->Stream_id] = plane_record->getAFreeBlock(false);
				plane_record->Data_wf[transaction->Stream_id]->Stream_id = transaction->Stream_id;
				gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
			}

			break;
		case Transaction_Source_Type::GC_WL:
			currentWordLineIndex = plane_record->GC_wf[transaction->Stream_id]->Current_page_write_index / oneShotBundleSize;
			if (transaction->address.BlockID != plane_record->GC_wf[transaction->Stream_id]->BlockID
				|| currentWordLineIndex != transactionWordLineId)
				return;

			oldPageWriteIndex = plane_record->GC_wf[transaction->Stream_id]->Current_page_write_index;
			newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
			InvalidateOneShotAbandonedPages(transaction->address, plane_record->GC_wf[transaction->Stream_id]->BlockID,
				oldPageWriteIndex, newPageWriteIndex);

			plane_record->GC_wf[transaction->Stream_id]->Current_page_write_index = newPageWriteIndex;
			//The GC write frontier is written to the end.  Its replacement holds relocated user
			//data, so it is a DATA block: see the note on the Data_wf branch above (N-51).
			if (plane_record->GC_wf[transaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
				plane_record->GC_wf[transaction->Stream_id] = plane_record->getAFreeBlock(false);
				plane_record->GC_wf[transaction->Stream_id]->Stream_id = transaction->Stream_id;
			}

			break;
		case Transaction_Source_Type::MAPPING:
			currentWordLineIndex = plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index / oneShotBundleSize;
			if (transaction->address.BlockID != plane_record->Translation_wf[transaction->Stream_id]->BlockID
				|| currentWordLineIndex != transactionWordLineId)
				return;

			oldPageWriteIndex = plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index;
			newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
			InvalidateOneShotAbandonedPages(transaction->address, plane_record->Translation_wf[transaction->Stream_id]->BlockID,
				oldPageWriteIndex, newPageWriteIndex);

			//The current write frontier block for translation pages is written to the end
			plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index = newPageWriteIndex;
			if (plane_record->Translation_wf[transaction->Stream_id]->Current_page_write_index == pagesPerBlock) {
				plane_record->Translation_wf[transaction->Stream_id] = plane_record->getAFreeBlock(true);
				plane_record->Translation_wf[transaction->Stream_id]->Stream_id = transaction->Stream_id;
				gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
			}
			break;
		default:
			break;
		}


		plane_record->checkBookkeepingCorrectness(transaction->address);
	}
}
