
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "FlashBlockManagerFDP.h"
#include "Stats.h"

namespace SSD_Components
{
    FlashBlockManagerFDP::FlashBlockManagerFDP(
        GCAndWLUnitBase* gc_and_wl_unit,
        unsigned int max_allowed_block_erase_count,
        unsigned int total_concurrent_streams_no,
        unsigned int channelCount,
        unsigned int chipsPerChannel,
        unsigned int dieNoPerChip,
        unsigned int planeNoPerDie,
        unsigned int blockNoPerPlane,
        unsigned int pagesNoPerBlock,
        RUHIsolationModes ruhIsolationType,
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
            channelCount,
            chipsPerChannel,
            dieNoPerChip,
            planeNoPerDie,
            blockNoPerPlane,
            pagesNoPerBlock,
            BlockAllocationSchemeType::FDP,
            flash_technology,
            pslc_enabled,
            pslc_reservation_percent,
            pslc_fold_high_watermark_percent,
            pslc_fold_low_watermark_percent,
            pslc_foldback_reserve_blocks_per_plane,
            pslc_max_erase_count),
            RuhIsolationMode_(ruhIsolationType),
          totalConcurrentStreamsNo_(total_concurrent_streams_no)
    {
        initializeBookkeepingData();
        PRINT_MESSAGE("FDP block manager is enabled");
    }

    void FlashBlockManagerFDP::initializeBookkeepingData()
    {
        /* M2.7 Checkpoint C.  The fixed, construction-time pSLC/native split
         * (D1): mirrors FlashBlockManagerMultiStream::initializeBookkeepingData's
         * own computation exactly (same formula, same "recompute here rather
         * than trust a passed-in value" rationale, same "zero whenever pSLC
         * is disabled -- reproduces every pre-Checkpoint-C FDP device exactly"
         * guarantee). Computed once, identical for every plane, never
         * recomputed afterward ("do not dynamically resize either pool"). */
        const unsigned int reservedBlocksPerPlane = PslcEnabled()
            ? SSD_Components::PslcCapacity::ReservedBlocksPerPlane(blocksPerPlane, pslc_reservation_percent_)
            : 0;
        pslc_reserved_blocks_per_plane_ = reservedBlocksPerPlane;

        plane_manager = new PlaneBookKeepingType * **[channelCount];
        for (unsigned int channelID = 0; channelID < channelCount; channelID++) {
            plane_manager[channelID] = new PlaneBookKeepingType * *[chipsPerChannel];
            for (unsigned int chipID = 0; chipID < chipsPerChannel; chipID++) {
                plane_manager[channelID][chipID] = new PlaneBookKeepingType * [diesPerChip];
                for (unsigned int dieID = 0; dieID < diesPerChip; dieID++) {
                    plane_manager[channelID][chipID][dieID] = new PlaneBookKeepingType[planesPerDie];

                    //Initialize plane bookkeeping data structure
                    for (unsigned int planeID = 0; planeID < planesPerDie; planeID++) {
                        plane_manager[channelID][chipID][dieID][planeID].Total_pages_count = blocksPerPlane * pagesPerBlock;
                        plane_manager[channelID][chipID][dieID][planeID].Free_pages_count = blocksPerPlane * pagesPerBlock;
                        plane_manager[channelID][chipID][dieID][planeID].Valid_pages_count = 0;
                        plane_manager[channelID][chipID][dieID][planeID].Invalid_pages_count = 0;
                        plane_manager[channelID][chipID][dieID][planeID].InvalidatedPagesOneShotProgramming = 0;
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
                            /* M2.7 Checkpoint C.  The LAST reservedBlocksPerPlane block IDs
                             * on every plane are carved out as PSLC, fixed at construction
                             * -- physical block IDs are never renumbered ("preserve native
                             * NAND block identities", "preserve physical PPA encoding"), and
                             * reserving the high end rather than the low end leaves the
                             * native frontiers' own low-to-high draw order (below) completely
                             * undisturbed whenever pSLC is disabled (reservedBlocksPerPlane==0,
                             * so this branch is never taken and behavior is byte-identical to
                             * before this checkpoint). Mirrors
                             * FlashBlockManagerMultiStream::initializeBookkeepingData's own
                             * carve-out exactly -- same condition, same pool routing, same
                             * Mode tag. */
                            if (reservedBlocksPerPlane > 0 && blockID >= blocksPerPlane - reservedBlocksPerPlane) {
                                plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID].Mode = BlockDensityMode::PSLC;
                                plane_manager[channelID][chipID][dieID][planeID].addToPslcFreeBlockPool(&plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID]);
                            } else {
                                plane_manager[channelID][chipID][dieID][planeID].addToFreeBlockPool(&plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID], false);
                            }
                        }

                        uint16_t total_ruh = NRG_ * NRUH_;
                        plane_manager[channelID][chipID][dieID][planeID].AllocationGroupCount = total_ruh * totalConcurrentStreamsNo_;
                        plane_manager[channelID][chipID][dieID][planeID].Data_wf = new BlockPoolSlotType * [total_ruh * totalConcurrentStreamsNo_];
                        plane_manager[channelID][chipID][dieID][planeID].Translation_wf = new BlockPoolSlotType * [total_ruh * totalConcurrentStreamsNo_];
                        plane_manager[channelID][chipID][dieID][planeID].GC_wf = new BlockPoolSlotType * [total_ruh * totalConcurrentStreamsNo_];
                        for (unsigned int stream_cntr = 0; stream_cntr < totalConcurrentStreamsNo_; stream_cntr++) {
                            for (uint16_t ruh_id = 0; ruh_id < total_ruh; ruh_id++) {
                                int id = managementId(stream_cntr, FDPPlacementIdentifierType::INVALID_VALUE, ruh_id);
                                plane_manager[channelID][chipID][dieID][planeID].Data_wf[id] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(false);
                                plane_manager[channelID][chipID][dieID][planeID].Data_wf[id]->Stream_id = stream_cntr;
                                plane_manager[channelID][chipID][dieID][planeID].Data_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                                plane_manager[channelID][chipID][dieID][planeID].Data_wf[id]->reclaimUnitId = ruh_id;
                                plane_manager[channelID][chipID][dieID][planeID].Translation_wf[id] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(true);
                                plane_manager[channelID][chipID][dieID][planeID].Translation_wf[id]->Stream_id = stream_cntr;
                                plane_manager[channelID][chipID][dieID][planeID].Translation_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                                plane_manager[channelID][chipID][dieID][planeID].Translation_wf[id]->reclaimUnitId = ruh_id;
                                plane_manager[channelID][chipID][dieID][planeID].GC_wf[id] = plane_manager[channelID][chipID][dieID][planeID].getAFreeBlock(false);
                                plane_manager[channelID][chipID][dieID][planeID].GC_wf[id]->Stream_id = stream_cntr;
                                plane_manager[channelID][chipID][dieID][planeID].GC_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                                plane_manager[channelID][chipID][dieID][planeID].GC_wf[id]->reclaimUnitId = ruh_id;
                            }
                        }

                        /* M2.7 Checkpoint B.  The PSLC_Data_wf shell only -- no
                         * physical pSLC carve-out and no block acquired here.
                         * Every slot starts null; Checkpoint C populates them
                         * lazily, on an RUH's first admitted pSLC write, per
                         * D2 ("do not allocate a permanent block/frontier to
                         * every RUH unless needed") -- deliberately NOT the
                         * eager-per-index pattern the native Data_wf/
                         * Translation_wf/GC_wf loop above uses, since eagerly
                         * giving all AllocationGroupCount indices their own
                         * block here could exhaust a small pSLC pool before a
                         * single host write ever lands (see the architecture
                         * document's Sec 1.1 finding #1). Sized to
                         * AllocationGroupCount, the same total_ruh *
                         * totalConcurrentStreamsNo_ index space the native
                         * frontiers above already use via managementId(), so
                         * GCAndWLUnitBase::isSafeFoldbackCandidate's existing,
                         * unmodified AllocationGroupCount-bounded scan is
                         * already correct for whatever Checkpoint C populates
                         * here later -- see the architecture document's Sec
                         * 1.2 finding #8. Gated on PslcEnabled() so a device
                         * built with the (default) pslc_enabled=false leaves
                         * PSLC_Data_wf null, exactly as before this
                         * checkpoint. */
                        if (PslcEnabled()) {
                            const unsigned int allocation_group_count =
                                plane_manager[channelID][chipID][dieID][planeID].AllocationGroupCount;
                            plane_manager[channelID][chipID][dieID][planeID].PSLC_Data_wf =
                                new BlockPoolSlotType * [allocation_group_count];
                            for (unsigned int id = 0; id < allocation_group_count; id++) {
                                plane_manager[channelID][chipID][dieID][planeID].PSLC_Data_wf[id] = nullptr;
                            }
                        }
                    }
                }
            }
        }
    }

    FlashBlockManagerFDP::~FlashBlockManagerFDP()
    {
    }

    /* N-61.  The FDP twin of the MultiStream query: the frontier a synthetic read
     * lands on is the one the allocator below selects, so the management id is
     * resolved the same way -- DEFAULT_RUH_, because a read carries no placement
     * identity of its own. */
    bool FlashBlockManagerFDP::NonexistingUserReadWouldConsumeFreeBlock(NVMTransactionFlashRD* readTransaction)
    {
        const int ruh = DEFAULT_RUH_;
        const int id = managementId(readTransaction->Stream_id, FDPPlacementIdentifierType::INVALID_VALUE, ruh);
        const auto& page_address = readTransaction->address;
        const PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];

        return plane_record->Data_wf[id]->Current_page_write_index + 1 == pagesPerBlock;
    }

    void FlashBlockManagerFDP::AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction)
    {
        int ruh = DEFAULT_RUH_;
        auto page_address = readTransaction->address;
        int id = managementId(readTransaction->Stream_id, FDPPlacementIdentifierType::INVALID_VALUE, ruh);

        PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
        plane_record->Valid_pages_count++;
        plane_record->Free_pages_count--;
        page_address.BlockID = plane_record->Data_wf[id]->BlockID;
        page_address.PageID = plane_record->Data_wf[id]->Current_page_write_index++;

        /* N-54, the same publication the MultiStream manager makes.  Only the
         * address travels: the frontier chosen above, its reclaim group and its
         * placement handle are untouched, and a read still carries no FDP placement
         * identity of its own, so these synthetic pages keep belonging to
         * DEFAULT_RUH_ exactly as before. */
        readTransaction->address = page_address;
        programTransactionIssued(page_address);

        //The current write frontier block is written to the end
        if (plane_record->Data_wf[id]->Current_page_write_index == pagesPerBlock) {
            //Assign a new write frontier block
            plane_record->Data_wf[id] = plane_record->getAFreeBlock(false);
            plane_record->Data_wf[id]->Stream_id = readTransaction->Stream_id;
            plane_record->Data_wf[id]->reclaimGroupId = DEFAULT_RGI_;
            plane_record->Data_wf[id]->reclaimUnitId = ruh;
            gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), page_address);
        }

        if (plane_record->Data_wf[id]->Current_page_write_index >= pagesPerBlock)
        {
            PRINT_ERROR("Free block allocation failed for Channel " << readTransaction->address.ChannelID
                << " Chip " << readTransaction->address.ChipID
                << " Die " << readTransaction->address.DieID
                << " Plane " << readTransaction->address.PlaneID);
        }


        plane_record->checkBookkeepingCorrectness(page_address);
    }

    /* B2b no-hint FDP.  Called once, at the top of
     * AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite, before any
     * mapping mutation, existing-page invalidation, or native/pSLC frontier
     * indexing -- for foreground (non-GC) writes only (GC relocation never
     * calls this: it reads identity from the victim block's own stored
     * fields, never from a host hint, so it never carries an unresolved
     * value in the first place).
     *
     * Idempotent: if this transaction was already validated (a retried
     * overfull write revisiting this same dispatcher, for instance), return
     * immediately without re-examining anything -- re-running validateFDPInfo
     * on an ALREADY-resolved DEFAULT_RUH_ value with already_resolved=false
     * would incorrectly reject it as if a host had explicitly named RUH 10. */
    void FlashBlockManagerFDP::ResolveForegroundPlacementIdentifier(NVMTransactionFlashWR* transaction)
    {
        if (transaction->fdpPlacementValidated) {
            return;
        }

        const uint16_t rgi = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
        const uint16_t ruh = transaction->fdpPlacementIdentifier.placementHandle;

        // Validates the RAW, pre-resolution value: an explicit handle 0-9 as
        // given, the complete absent-hint pair as a no-op (not an error), or
        // anything else (explicit RUH 10, out-of-range, a partial sentinel)
        // fatally rejected -- before this transaction has caused ANY mapping
        // mutation, existing-page invalidation, or frontier indexing.
        validateFDPInfo(transaction->source, rgi, ruh, /*already_resolved=*/false);

        if (ruh == FDPPlacementIdentifierType::INVALID_VALUE) {
            // validateFDPInfo above already confirmed rgi is ALSO
            // INVALID_VALUE (the complete-pair contract) -- a partial
            // sentinel would have fatally rejected before this line.
            transaction->fdpPlacementIdentifier.reclaimGroupIdentifier = DEFAULT_RGI_;
            transaction->fdpPlacementIdentifier.placementHandle = DEFAULT_RUH_;
        }
        transaction->fdpPlacementValidated = true;
    }

    void FlashBlockManagerFDP::AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
    {
        validateFDPInfo(flashWriteTransaction->source, flashWriteTransaction->fdpPlacementIdentifier.reclaimGroupIdentifier, flashWriteTransaction->fdpPlacementIdentifier.placementHandle, flashWriteTransaction->fdpPlacementValidated);

        int ruh = flashWriteTransaction->fdpPlacementIdentifier.placementHandle;
        int rgi = flashWriteTransaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
        int id = managementId(flashWriteTransaction->Stream_id, rgi, ruh);

        PlaneBookKeepingType* plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];
        plane_record->Valid_pages_count++;
        plane_record->Free_pages_count--;
        flashWriteTransaction->address.BlockID = plane_record->Data_wf[id]->BlockID;
        flashWriteTransaction->address.PageID = plane_record->Data_wf[id]->Current_page_write_index++;
        
        programTransactionIssued(flashWriteTransaction->address);

        //The current write frontier block is written to the end
        if (plane_record->Data_wf[id]->Current_page_write_index == pagesPerBlock) {
            //Assign a new write frontier block
            plane_record->Data_wf[id] = plane_record->getAFreeBlock(false);
            plane_record->Data_wf[id]->Stream_id = flashWriteTransaction->Stream_id;
            plane_record->Data_wf[id]->reclaimGroupId = rgi;
            plane_record->Data_wf[id]->reclaimUnitId = ruh;
            gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), flashWriteTransaction->address);
        }

        if (plane_record->Data_wf[id]->Current_page_write_index >= pagesPerBlock) {
            PRINT_ERROR("Free block allocation failed for Channel " << flashWriteTransaction->address.ChannelID
                << " Chip " << flashWriteTransaction->address.ChipID
                << " Die " << flashWriteTransaction->address.DieID
                << " Plane " << flashWriteTransaction->address.PlaneID);
        }

        /* M2.7 Checkpoint D.  Mirrors FlashBlockManagerMultiStream::
         * AllocateBlockPageUserWrite's own M2.5 Checkpoint 4 (Stage 7/8) fix
         * exactly -- a required correctness finding, not an invented
         * addition: this write reached the native allocator either because
         * pSLC is disabled (pslc_enabled_ guards that out below) or because
         * PslcAdmissionOpen was false, including the hysteresis-closed
         * state. While admission stays closed, EVERY further write on this
         * plane takes this native path, never AllocateBlockPagePslcUserWrite
         * -- so if fold-back's only trigger were there (as it was before
         * this checkpoint; see that function's own CheckFoldbackRequired
         * call), nothing would ever ask it to run again once admission
         * closed, and the pool could never drain or reopen. Checking here
         * too closes that gap: fold-back gets a chance on every write to
         * this plane regardless of which allocator serviced it -- the same
         * guarantee MultiStream's own, already-qualified pSLC has had since
         * M2.5, now extended to FDP. */
        if (PslcEnabled()) {
            gc_and_wl_unit->CheckFoldbackRequired(flashWriteTransaction->address);
        }

        plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
    }

    /* M2.7 Checkpoint C.  The index into PSLC_Data_wf (and, via the shared
     * managementId formula, the same index native Data_wf/Translation_wf/
     * GC_wf already use) for this transaction's own FDP placement identity.
     * Called polymorphically from AddressMappingUnitPageLevel's single,
     * shared foreground-write call site -- no FDP-specific branch exists
     * there.
     *
     * The one-reclaim-group assumption (D4's "current single-reclaim-group
     * model") stays explicit and enforced, not merely assumed: managementId's
     * own formula ignores rgi (NRG_ == 1, so every valid rgi is 0), and
     * validateFDPInfo -- called by every allocator that reaches this,
     * including AllocateBlockPagePslcUserWrite below -- already rejects any
     * USERIO transaction whose rgi is >= NRG_ before this index is ever
     * computed from it. Two placement identities can therefore alias to the
     * same index only if they share the same ruh (rgi is never incorporated),
     * and ruh values are themselves unique per RUH by construction -- so
     * there is no aliasing between distinct SUPPORTED domains today. The
     * private research backlog (Task 9) already tracks fixing managementId
     * itself for both native and pSLC frontiers together, the day NRG_ > 1
     * is ever supported; this checkpoint does not touch that. */
    int FlashBlockManagerFDP::ResolvePslcFrontierIndex(const NVMTransactionFlashWR* transaction) const
    {
        return managementId(transaction->Stream_id, transaction->fdpPlacementIdentifier.reclaimGroupIdentifier,
            transaction->fdpPlacementIdentifier.placementHandle);
    }

    /* M2.7 Checkpoint C.  The pSLC counterpart of AllocateBlockPageUserWrite
     * above, drawing from PSLC_Data_wf/PSLC_Free_block_pool instead of
     * Data_wf/Free_block_pool -- structurally the same shape as
     * FlashBlockManagerMultiStream::AllocateBlockPagePslcUserWrite, so a
     * reviewer comparing the two sees exactly what differs: this one indexes
     * by ResolvePslcFrontierIndex() (managementId(stream, rgi, ruh)) instead
     * of the flat stream_id, and assigns the ACQUIRED block's own
     * reclaimGroupId/reclaimUnitId from the transaction's placement identity,
     * not from a bare stream.
     *
     * The caller (AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite)
     * is required to have already confirmed PslcAdmissionOpen() -- called
     * with this SAME index and PslcAllowsLazyFrontierAcquisition()==true --
     * for this plane/transaction before calling this; it is never reached
     * otherwise. Single-threaded, synchronous call from that same site, with
     * no intervening simulation step between the two calls, so there is no
     * check-then-allocate race: if PSLC_Data_wf[id] is null here,
     * PslcAdmissionOpen already confirmed PSLC_Free_block_pool was non-empty
     * moments ago, and nothing in between could have emptied it. */
    void FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
    {
        validateFDPInfo(flashWriteTransaction->source, flashWriteTransaction->fdpPlacementIdentifier.reclaimGroupIdentifier, flashWriteTransaction->fdpPlacementIdentifier.placementHandle, flashWriteTransaction->fdpPlacementValidated);

        const uint16_t rgi = flashWriteTransaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
        const uint16_t ruh = flashWriteTransaction->fdpPlacementIdentifier.placementHandle;
        const int id = ResolvePslcFrontierIndex(flashWriteTransaction);

        PlaneBookKeepingType* plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];

        /* D2's exclusive-ownership assignment happens HERE and only here (and
         * at the rollover-replacement acquisition below): a block's identity
         * fields are written the instant it leaves PSLC_Free_block_pool, then
         * left untouched for as long as this RUH owns it. */
        if (plane_record->PSLC_Data_wf[id] == nullptr) {
            BlockPoolSlotType* acquired = plane_record->getAFreePslcBlock();
            if (acquired == nullptr) {
                PRINT_ERROR("FlashBlockManagerFDP::AllocateBlockPagePslcUserWrite: PslcAdmissionOpen "
                    "reported a free pSLC block was available, but none could be drawn. Admission and pool "
                    "state have disagreed.")
            }
            acquired->Stream_id = flashWriteTransaction->Stream_id;
            acquired->reclaimGroupId = rgi;
            acquired->reclaimUnitId = ruh;
            plane_record->PSLC_Data_wf[id] = acquired;
        }
        BlockPoolSlotType* block = plane_record->PSLC_Data_wf[id];

        plane_record->Valid_pages_count++;
        plane_record->Free_pages_count--;
        // The pSLC-specific occupancy counter, kept separate from the
        // device-wide Valid_pages_count above, mirroring
        // FlashBlockManagerMultiStream's own accounting exactly.
        plane_record->PSLC_Valid_pages_count++;
        flashWriteTransaction->address.BlockID = block->BlockID;
        // The Nth logical write on a pSLC block lands at physical page
        // N*bits_per_cell, not a 1:1 mapping -- the same stride
        // FlashBlockManagerMultiStream's own pSLC write already uses.
        flashWriteTransaction->address.PageID = SSD_Components::PslcCapacity::PhysicalPageIdForLogicalWrite(
            block->Current_page_write_index, BlockDensityMode::PSLC, flash_technology_);
        // Resolved once here, carried unchanged through dispatch -- the same
        // pattern IsOneShotProgram/OneShotProgramBundleSize already
        // established, and the same assignment FlashBlockManagerMultiStream's
        // own pSLC write already makes.
        flashWriteTransaction->Mode = BlockDensityMode::PSLC;
        block->Current_page_write_index++;
        programTransactionIssued(flashWriteTransaction->address);

        const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(flash_technology_);
        const unsigned int effective_cap = pagesPerBlock / bits;
        if (block->Current_page_write_index == effective_cap) {
            BlockPoolSlotType* replacement = plane_record->getAFreePslcBlock();
            if (replacement != nullptr) {
                replacement->Stream_id = flashWriteTransaction->Stream_id;
                replacement->reclaimGroupId = rgi;
                replacement->reclaimUnitId = ruh;
            }
            // No replacement means admission closes for this (stream, RUH)
            // for now -- fold-back may still free a block later, and
            // PslcAdmissionOpen/this function's own re-acquisition above will
            // pick it up on the next write. Deliberately NOT calling
            // gc_and_wl_unit->CheckGcRequired here: a pSLC frontier rollover
            // is not a native-pool event, and the native GC threshold must
            // never be driven by pSLC occupancy -- same reasoning
            // FlashBlockManagerMultiStream's own rollover already follows.
            plane_record->PSLC_Data_wf[id] = replacement;
        }

        // Checked on every pSLC write, not only at frontier rollover:
        // occupancy is a page-granular quantity, and the high watermark must
        // close admission at the page it is crossed. gc_and_wl_unit is never
        // null here -- PslcEnabled() (which gated the caller's routing
        // decision) is only ever true once this manager has been constructed
        // with a real GC/WL unit.
        gc_and_wl_unit->CheckFoldbackRequired(flashWriteTransaction->address);

        plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
    }

    void FlashBlockManagerFDP::AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress& oldAddress)
    {
        PlaneBookKeepingType* plane_record = &plane_manager[flashWriteTransaction->address.ChannelID][flashWriteTransaction->address.ChipID][flashWriteTransaction->address.DieID][flashWriteTransaction->address.PlaneID];
        plane_record->Valid_pages_count++;
        plane_record->Free_pages_count--;
        
        int id;
        int oldRuh = plane_manager[oldAddress.ChannelID][oldAddress.ChipID][oldAddress.DieID][oldAddress.PlaneID].Blocks[oldAddress.BlockID].reclaimUnitId;
        int oldRgi = plane_manager[oldAddress.ChannelID][oldAddress.ChipID][oldAddress.DieID][oldAddress.PlaneID].Blocks[oldAddress.BlockID].reclaimGroupId;
        validateFDPInfo(flashWriteTransaction->source, oldRgi, oldRuh);
        //The current write frontier block is written to the end
        switch (RuhIsolationMode_)
        {
        case RUHIsolationModes::INITIALLY_ISOLATED:
            id = managementId(flashWriteTransaction->Stream_id, DEFAULT_RGI_, DEFAULT_RUH_);
            flashWriteTransaction->address.BlockID = plane_record->GC_wf[id]->BlockID;
            flashWriteTransaction->address.PageID = plane_record->GC_wf[id]->Current_page_write_index++;
            /* A GC copy is a program in flight on this block too: CanExecuteGcWl must see it,
             * or this block, once full, is picked while its last programs are still queued and
             * their pages carry no LPA yet. Decremented on the GC write's completion.
             * Ported from commit baad989917a0. */
            programTransactionIssued(flashWriteTransaction->address);
            if (plane_record->GC_wf[id]->Current_page_write_index == pagesPerBlock) {
                //Assign a new write frontier block
                plane_record->GC_wf[id] = plane_record->getAFreeBlock(false);
                plane_record->GC_wf[id]->Stream_id = flashWriteTransaction->Stream_id;
                plane_record->GC_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                plane_record->GC_wf[id]->reclaimUnitId = DEFAULT_RUH_;
                gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), flashWriteTransaction->address);
            }
            break;
        case RUHIsolationModes::PERSISTENTLY_ISOLATED:
            id = managementId(flashWriteTransaction->Stream_id, oldRgi, oldRuh);
            flashWriteTransaction->address.BlockID = plane_record->GC_wf[id]->BlockID;
            flashWriteTransaction->address.PageID = plane_record->GC_wf[id]->Current_page_write_index++;
            /* A GC copy is a program in flight on this block too: CanExecuteGcWl must see it,
             * or this block, once full, is picked while its last programs are still queued and
             * their pages carry no LPA yet. Decremented on the GC write's completion.
             * Ported from commit baad989917a0. */
            programTransactionIssued(flashWriteTransaction->address);
            if (plane_record->GC_wf[id]->Current_page_write_index == pagesPerBlock) {
                //Assign a new write frontier block
                plane_record->GC_wf[id] = plane_record->getAFreeBlock(false);
                plane_record->GC_wf[id]->Stream_id = flashWriteTransaction->Stream_id;
                plane_record->GC_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                plane_record->GC_wf[id]->reclaimUnitId = oldRuh;
                gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), flashWriteTransaction->address);
            }
            break;
        default:
            PRINT_ERROR("Unhandled RUH Isolation Mode in FDP block manager");
            exit(1);
        }

        if (plane_record->GC_wf[id]->Current_page_write_index >= pagesPerBlock) {
            PRINT_ERROR("Free block allocation failed for Channel " << flashWriteTransaction->address.ChannelID
                << " Chip " << flashWriteTransaction->address.ChipID
                << " Die " << flashWriteTransaction->address.DieID
                << " Plane " << flashWriteTransaction->address.PlaneID);
        }
        plane_record->checkBookkeepingCorrectness(flashWriteTransaction->address);
    }

    void FlashBlockManagerFDP::AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type streamId, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType& placement)
    {
        /* B2b no-hint FDP.  Validate the RAW, pre-resolution placement FIRST --
         * on the original (possibly complete-absent-pair) fields, exactly the
         * same validate-before-resolve order ResolveForegroundPlacementIdentifier
         * uses for ordinary foreground writes. Resolving INVALID_VALUE to
         * DEFAULT_RUH_/DEFAULT_RGI_ BEFORE validating (the previous order here)
         * would have validateFDPInfo see a USERIO request carrying ruh==10,
         * which its own host-facing MAXPIDS_ bound fatally rejects -- exactly
         * the bug this reorder avoids. */
        validateFDPInfo(Transaction_Source_Type::USERIO, placement.reclaimGroupIdentifier, placement.placementHandle);

        /* The placement intent the workload would have supplied, resolved the same
         * way a normal user write resolves it -- the SSD owns the
         * placement-handle-to-reclaim-unit decision, and nothing above it builds a
         * reclaim unit.  With no intent expressed (now KNOWN, by the validate call
         * above, to be the complete absent-hint pair and nothing else), the
         * device's own default applies, which is what an unhinted write gets. */
        int ruh = placement.placementHandle == FDPPlacementIdentifierType::INVALID_VALUE
            ? (int)DEFAULT_RUH_ : (int)placement.placementHandle;
        int rgi = placement.reclaimGroupIdentifier == FDPPlacementIdentifierType::INVALID_VALUE
            ? (int)DEFAULT_RGI_ : (int)placement.reclaimGroupIdentifier;
        int id = managementId(streamId, rgi, ruh);

        if (page_addresses.size() > pagesPerBlock) {
            PRINT_ERROR("Error while precondition a physical block: the size of the address list is larger than the pages_no_per_block!")
        }

        PlaneBookKeepingType* plane_record = &plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];
        if (plane_record->Data_wf[id]->Current_page_write_index > 0) {
            PRINT_ERROR("Illegal operation: the AllocatePagesAndInvalidateRemainingPreconditioning function should be executed for an erased block!")
        }

        //Assign physical addresses
        for (size_t i = 0; i < page_addresses.size(); i++) {
            plane_record->Valid_pages_count++;
            plane_record->Free_pages_count--;
            page_addresses[i].BlockID = plane_record->Data_wf[id]->BlockID;
            page_addresses[i].PageID = plane_record->Data_wf[id]->Current_page_write_index++;
            plane_record->checkBookkeepingCorrectness(page_addresses[i]);
        }

        //Invalidate the remaining pages in the block
        NVM::FlashMemory::PhysicalPageAddress target_address(plane_address);
        while (plane_record->Data_wf[id]->Current_page_write_index < pagesPerBlock) {
            target_address.BlockID = plane_record->Data_wf[id]->BlockID;
            target_address.PageID = plane_record->Data_wf[id]->Current_page_write_index++;
            InvalidatePageInPreconditioning(target_address);
            plane_record->checkBookkeepingCorrectness(plane_address);
        }

        //Update the write frontier
        plane_record->Data_wf[id] = plane_record->getAFreeBlock(false);
        plane_record->Data_wf[id]->Stream_id = streamId;
        plane_record->Data_wf[id]->reclaimGroupId = DEFAULT_RGI_;
        plane_record->Data_wf[id]->reclaimUnitId = ruh;

        if (plane_record->Data_wf[id]->Current_page_write_index >= pagesPerBlock) {
            PRINT_ERROR("Free block allocation failed for Channel " << plane_address.ChannelID
                << " Chip " << plane_address.ChipID
                << " Die " << plane_address.DieID
                << " Plane " << plane_address.PlaneID);
        }
    }

    void FlashBlockManagerFDP::AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc)
    {

        validateFDPInfo(transaction->source, transaction->fdpPlacementIdentifier.reclaimGroupIdentifier, transaction->fdpPlacementIdentifier.placementHandle);

        int ruh = transaction->fdpPlacementIdentifier.placementHandle;
        int rgi = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
        int id = managementId(transaction->Stream_id, rgi, ruh);

        PlaneBookKeepingType* plane_record = &plane_manager[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID];
        plane_record->Valid_pages_count++;
        plane_record->Free_pages_count--;
        transaction->address.BlockID = plane_record->Translation_wf[id]->BlockID;
        transaction->address.PageID = plane_record->Translation_wf[id]->Current_page_write_index++;
        
        programTransactionIssued(transaction->address);

        //The current write frontier block for translation pages is written to the end
        if (plane_record->Translation_wf[id]->Current_page_write_index == pagesPerBlock) {
            //Assign a new write frontier block
            plane_record->Translation_wf[id] = plane_record->getAFreeBlock(true);
            plane_record->Translation_wf[id]->Stream_id = transaction->Stream_id;
            plane_record->Translation_wf[id]->reclaimGroupId = rgi;
            plane_record->Translation_wf[id]->reclaimUnitId = ruh;
            if (!is_for_gc) {
                gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
            }
        }
        
        plane_record->checkBookkeepingCorrectness(transaction->address);
    }


    void FlashBlockManagerFDP::SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int oneShotBundleSize)
    {
        if (oneShotBundleSize < 2) {
            return;
        }

        validateFDPInfo(transaction->source, transaction->fdpPlacementIdentifier.reclaimGroupIdentifier, transaction->fdpPlacementIdentifier.placementHandle);

        int ruh = transaction->fdpPlacementIdentifier.placementHandle;
        int rgi = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
        int id = managementId(transaction->Stream_id, rgi, ruh);

        PlaneBookKeepingType* plane_record = &plane_manager[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID];

        unsigned int transactionWordLineId = transaction->address.PageID / oneShotBundleSize;
        unsigned int currentWordLineIndex = 0;
        unsigned int oldPageWriteIndex = 0;
        unsigned int newPageWriteIndex = 0;
        switch (transaction->source)
        {
        case Transaction_Source_Type::CACHE:
        case Transaction_Source_Type::USERIO:
            currentWordLineIndex = plane_record->Data_wf[id]->Current_page_write_index / oneShotBundleSize;
            if (transaction->address.BlockID != plane_record->Data_wf[id]->BlockID
                || currentWordLineIndex != transactionWordLineId)
                return;

            oldPageWriteIndex = plane_record->Data_wf[id]->Current_page_write_index;
            newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
            InvalidateOneShotAbandonedPages(transaction->address, plane_record->Data_wf[id]->BlockID,
                oldPageWriteIndex, newPageWriteIndex);

            plane_record->Data_wf[id]->Current_page_write_index = newPageWriteIndex;
            //The current write frontier block for user data is written to the end, so take a
            //fresh one.  It must be taken as a DATA block: getAFreeBlock's argument sets
            //Holds_mapping_data on the block it hands back, and this frontier goes on to hold
            //user data.  Asking for a mapping block here marks a data block as a translation
            //block, and garbage collection later reads its data LPAs as MVPNs (N-51).
            if (plane_record->Data_wf[id]->Current_page_write_index == pagesPerBlock) {
                plane_record->Data_wf[id] = plane_record->getAFreeBlock(false);
                plane_record->Data_wf[id]->Stream_id = transaction->Stream_id;
                plane_record->Data_wf[id]->reclaimGroupId = rgi;
                plane_record->Data_wf[id]->reclaimUnitId = ruh;
                gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
            }

            break;
        case Transaction_Source_Type::GC_WL:
            /* N-57.  Address the frontier the ALLOCATOR used, not the one the
             * transaction's handle names.  `AllocateBlockPageForGcWrite` sends every GC
             * relocation under INITIALLY_ISOLATED into the single shared
             * `GC_wf[DEFAULT_RUH_]` -- that co-location is the mode's contract and is not
             * changed here -- while a GC transaction carries its VICTIM's handle, 0..9 for
             * an explicit host page.  The `id` computed above from that handle therefore
             * named a frontier the write was never in, the block-identity test below could
             * not match, and the seal returned without retiring the abandoned part of the
             * partial one-shot wordline.  Later GC allocations then programmed those very
             * pages, which is what this simulator's own sealing mechanism exists to prevent.
             *
             * Under PERSISTENTLY_ISOLATED the allocator uses the victim's handle, which is
             * exactly what the transaction carries, so `id` is already right and nothing
             * about that mode -- or about N-52's replacement identities below -- changes. */
            if (RuhIsolationMode_ == RUHIsolationModes::INITIALLY_ISOLATED) {
                id = managementId(transaction->Stream_id, DEFAULT_RGI_, DEFAULT_RUH_);
            }
            currentWordLineIndex = plane_record->GC_wf[id]->Current_page_write_index / oneShotBundleSize;
            if (transaction->address.BlockID != plane_record->GC_wf[id]->BlockID
                || currentWordLineIndex != transactionWordLineId)
                return;

            oldPageWriteIndex = plane_record->GC_wf[id]->Current_page_write_index;
            newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
            InvalidateOneShotAbandonedPages(transaction->address, plane_record->GC_wf[id]->BlockID,
                oldPageWriteIndex, newPageWriteIndex);

            plane_record->GC_wf[id]->Current_page_write_index = newPageWriteIndex;
            //The GC write frontier is written to the end.  Its replacement holds relocated user
            //data, so it is a DATA block: see the note on the Data_wf branch above (N-51).
            if (plane_record->GC_wf[id]->Current_page_write_index == pagesPerBlock) {
                plane_record->GC_wf[id] = plane_record->getAFreeBlock(false);
                plane_record->GC_wf[id]->Stream_id = transaction->Stream_id;
                /* A frontier block carries the FDP identity of the data it will hold, and every
                 * other path that takes one sets it.  Leaving it at the INVALID_VALUE that
                 * Erase() restores is not merely untidy: garbage collection reads a victim
                 * block's identity back out to place the relocated copy, so this block would
                 * later hand 0xFFFF to managementId, which indexes the per-handle frontier
                 * arrays -- eleven entries per stream -- with it (N-52).
                 *
                 * These are the values AllocateBlockPageForGcWrite assigns under
                 * PERSISTENTLY_ISOLATED, which is the only mode that reaches this branch: the
                 * group is always the default, and the handle is the victim's, which garbage
                 * collection has already copied into this transaction. */
                plane_record->GC_wf[id]->reclaimGroupId = DEFAULT_RGI_;
                plane_record->GC_wf[id]->reclaimUnitId = ruh;
            }

            break;
        case Transaction_Source_Type::MAPPING:
            currentWordLineIndex = plane_record->Translation_wf[id]->Current_page_write_index / oneShotBundleSize;
            if (transaction->address.BlockID != plane_record->Translation_wf[id]->BlockID
                || currentWordLineIndex != transactionWordLineId)
                return;

            oldPageWriteIndex = plane_record->Translation_wf[id]->Current_page_write_index;
            newPageWriteIndex = (currentWordLineIndex + 1) * oneShotBundleSize;
            InvalidateOneShotAbandonedPages(transaction->address, plane_record->Translation_wf[id]->BlockID,
                oldPageWriteIndex, newPageWriteIndex);

            plane_record->Translation_wf[id]->Current_page_write_index = newPageWriteIndex;
            //The current write frontier block for translation pages is written to the end
            if (plane_record->Translation_wf[id]->Current_page_write_index == pagesPerBlock) {
                plane_record->Translation_wf[id] = plane_record->getAFreeBlock(true);
                plane_record->Translation_wf[id]->Stream_id = transaction->Stream_id;
                /* Same obligation as the GC frontier above, with the rule the ordinary
                 * translation path uses: the identity is the transaction's own (N-52). */
                plane_record->Translation_wf[id]->reclaimGroupId = rgi;
                plane_record->Translation_wf[id]->reclaimUnitId = ruh;
                gc_and_wl_unit->CheckGcRequired(plane_record->getFreeBlockPoolSize(), transaction->address);
            }
            break;
        default:
            break;
        }


        plane_record->checkBookkeepingCorrectness(transaction->address);
    }

}