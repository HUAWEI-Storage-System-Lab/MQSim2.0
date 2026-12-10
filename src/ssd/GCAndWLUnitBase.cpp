#include <set>
#include "GCAndWLUnitBase.h"
#include "AddressMappingUnitBase.h"
#include "FlashBlockManagerBase.h"
#include "TSUBase.h"

namespace SSD_Components
{
	const char* ToCString(GC_Block_Selection_Policy_Type policy)
	{
		switch (policy) {
		case GC_Block_Selection_Policy_Type::GREEDY:     return "GREEDY";
		case GC_Block_Selection_Policy_Type::RGA:        return "RGA";
		case GC_Block_Selection_Policy_Type::RANDOM:     return "RANDOM";
		case GC_Block_Selection_Policy_Type::RANDOM_P:   return "RANDOM_P";
		case GC_Block_Selection_Policy_Type::RANDOM_PP:  return "RANDOM_PP";
		case GC_Block_Selection_Policy_Type::FIFO:       return "FIFO";
		}
		return "unknown";
	}

	GCAndWLUnitBase::GCAndWLUnitBase(
            const sim_object_id_type& id,
            AddressMappingUnitBase* address_mapping_unit,
            FlashBlockManagerBase* block_manager,
            TSUBase* tsu,
            NVMPHYONFI* flash_controller,
            GC_Block_Selection_Policy_Type block_selection_policy,
            double gc_threshold,
            bool preemptible_gc_enabled,
            double gc_hard_threshold,
            unsigned int channel_count,
            unsigned int chipsPerChannel,
            unsigned int die_no_per_chip,
            unsigned int plane_no_per_die,
            unsigned int block_no_per_plane,
            unsigned int page_no_per_block,
            unsigned int sector_no_per_page,
            bool use_copyback,
            double rho,
            unsigned int max_ongoing_gc_reqs_per_plane,
            bool dynamic_wearleveling_enabled,
            bool static_wearleveling_enabled,
            unsigned int static_wearleveling_threshold,
            int seed,
            DeviceStats& device_stats)
            : SimObject(id),
              block_selection_policy(block_selection_policy),
              address_mapping_unit(address_mapping_unit),
              block_manager(block_manager),
              tsu(tsu),
              flash_controller(flash_controller),
              device_stats_(device_stats),
              force_gc(false),
              gc_threshold(gc_threshold),
              use_copyback(use_copyback),
              dynamic_wearleveling_enabled(dynamic_wearleveling_enabled),
              static_wearleveling_enabled(static_wearleveling_enabled),
              static_wearleveling_threshold(static_wearleveling_threshold),
              preemptible_gc_enabled(preemptible_gc_enabled),
              gc_hard_threshold(gc_hard_threshold),
              max_ongoing_gc_reqs_per_plane(max_ongoing_gc_reqs_per_plane),
              random_generator(seed),
              channel_count(channel_count),
              chipsPerChannel(chipsPerChannel),
              die_no_per_chip(die_no_per_chip),
              plane_no_per_die(plane_no_per_die),
              block_no_per_plane(block_no_per_plane),
              pages_no_per_block(page_no_per_block),
              sector_no_per_page(sector_no_per_page)
	{
		block_pool_gc_threshold = (unsigned int)(gc_threshold * (double)block_no_per_plane);
		if (block_pool_gc_threshold < 1) {
			block_pool_gc_threshold = 1;
		}
		block_pool_gc_hard_threshold = (unsigned int)(gc_hard_threshold * (double)block_no_per_plane);
		if (block_pool_gc_hard_threshold < 1) {
			block_pool_gc_hard_threshold = 1;
		}
		random_pp_threshold = (unsigned int)(rho * pages_no_per_block);
		if (block_pool_gc_threshold < max_ongoing_gc_reqs_per_plane) {
			block_pool_gc_threshold = max_ongoing_gc_reqs_per_plane;
		}
	}

	void GCAndWLUnitBase::SetupTriggers()
	{
		SimObject::SetupTriggers();
		flash_controller->ConnectToTransactionServicedSignal(handleTransactionServicedSignalFromPHY, this);
	}

	void GCAndWLUnitBase::handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction)
	{
		GCAndWLUnitBase* self = static_cast<GCAndWLUnitBase*>(context);
		PlaneBookKeepingType* pbke = &(self->block_manager->plane_manager[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID]);

		switch (transaction->source) {
			case Transaction_Source_Type::USERIO:
			case Transaction_Source_Type::MAPPING:
			case Transaction_Source_Type::CACHE:
				switch (transaction->type)
				{
					case Transaction_Type::READ:
						self->block_manager->ReadTransactionServiced(transaction->address);
						break;
					case Transaction_Type::WRITE:
						self->block_manager->ProgramTransactionServiced(transaction->address);
						/* M2.7 Checkpoint E liveness repair, part 2 (event-driven
						 * fold-back recheck, forensically verified -- see
						 * docs/pslc/M2.7_FDP_PSLC_QUALIFICATION.md).
						 * CheckFoldbackRequired's only other trigger is a new
						 * host write landing on this plane -- the "idle-time
						 * secondary trigger" this function's own declaration
						 * comment already notes as "intentionally not
						 * implemented... tracked as a separate gap". Proven
						 * materially incomplete: under sustained one-shot
						 * programming pressure a pSLC block's own last
						 * constituent write can complete strictly after the
						 * finite workload's last host write, at which point the
						 * write-issuance trigger never fires again and an
						 * otherwise-eligible block is never reconsidered.
						 *
						 * Deliberately NOT an unconditional recheck on every
						 * pSLC completion -- that was tried and tested
						 * end-to-end; it legitimately causes fold-back to react
						 * earlier than five existing tests' own orchestration
						 * assumed (all five now updated to construct their
						 * scenarios deterministically instead of relying on
						 * that incidental delay -- see
						 * test_pslc_foldback_migration.cpp,
						 * test_pslc_foldback_tlc.cpp,
						 * test_pslc_foldback_concurrency.cpp,
						 * test_pslc_foldback_adversarial.cpp and
						 * test_fdp_pslc_foldback_migration.cpp). This instead
						 * only re-asks when PslcFoldbackAwaitingProgramCompletion
						 * is set, which CheckFoldbackRequired itself only sets
						 * when a real scan already ran, fold-back was genuinely
						 * required, and the ONE reason nothing was selected is
						 * that an otherwise-eligible candidate still had an
						 * outstanding program -- the exact condition this
						 * specific completion can resolve.
						 * ProgramTransactionServiced above already updated that
						 * candidate's own ongoing-program count before this
						 * check runs, so the recheck sees current state, not
						 * stale state. If the recheck still finds nothing (some
						 * OTHER candidate is still outstanding), it re-sets the
						 * same flag and the next relevant completion tries
						 * again; no new event type, no polling, no timeout --
						 * same synchronous, reentrant-safe call this plane's own
						 * write-issuance sites already make from this identical
						 * PHY-completion signal handler. */
						if (transaction->Mode == BlockDensityMode::PSLC
							&& self->block_manager->PslcEnabled()
							&& pbke->PslcFoldbackAwaitingProgramCompletion) {
							self->CheckFoldbackRequired(transaction->address);
						}
						/* P2.3 GC forward-progress repair (write-only plateau).
						 *
						 * A block can be fully written, hold invalid pages, and still be
						 * refused by isSafeGcWlCandidate purely because
						 * Ongoing_user_program_count > 0 -- a program this exact signal
						 * is now reporting as complete. ProgramTransactionServiced above
						 * already applied that decrement, so IsHavingOngoingProgram
						 * reflects post-completion state: false here means THIS
						 * completion was the one that took the count to zero, i.e. the
						 * block may have just become a legitimate victim.
						 *
						 * Before this, the only things that ever re-ran CheckGcRequired
						 * for a plane with parked (overfull) writes were (a) the
						 * one-shot check AddressMappingUnitPageLevel::
						 * mangeUnsuccessfulTranslation already performs at park time, and
						 * (b) an erase completing on that same plane (see the erase branch
						 * below). Once host-side generation is exhausted and no GC has
						 * ever executed on the plane (nothing to erase, so (b) can never
						 * fire), a park-time miss was permanent even though later program
						 * completions kept making victims genuinely available -- measured
						 * directly: 16 blocks crossed this exact threshold strictly after
						 * the last CheckGcRequired call in the P2.3 reproducer, with zero
						 * resumptions. This call closes that gap with the same event this
						 * plane's erase-completion branch already uses to re-arm fold-back
						 * and GC admission -- no new event type, no polling, no timer.
						 *
						 * Gated on both the zero-transition (skip when this completion
						 * did not change eligibility -- most completions leave the count
						 * above zero) and HasOverfullPendingTransactions (skip when
						 * nothing is actually parked waiting for capacity on this plane),
						 * so a plane with no capacity pressure never pays for this check.
						 * CheckGcRequired's own admission gates (concurrency, N-61 F>K)
						 * and victim-safety checks (isSafeGcWlCandidate, the
						 * Ongoing_erase_operations membership test, GCWLStarted's
						 * synchronous state-machine update at selection) are unchanged and
						 * already safe against being invoked repeatedly for the same
						 * plane in the same instant -- a block that gets selected is
						 * marked ineligible for any subsequent call before this one
						 * returns, so this cannot double-admit or double-erase a block. */
						if (!self->block_manager->IsHavingOngoingProgram(transaction->address)
							&& self->address_mapping_unit->HasOverfullPendingTransactions(transaction->address)) {
							self->CheckGcRequired(pbke->getFreeBlockPoolSize(), transaction->address);
						}
						break;
					default:
						PRINT_ERROR("Unexpected situation in the GCAndWLUnitBase function!")
				}
				if (self->block_manager->BlockHasOngoingGcWl(transaction->address)) {
					/* EXECUTE A POSTPONED GC EXACTLY ONCE. Erase_transaction is set when the GC
					 * executes and cleared by the block's Erase(). Reads no longer wait for the
					 * barrier, so a read served from a block whose GC is already in progress can
					 * complete here -- and without this guard that second completion executed the
					 * GC AGAIN on the same block, which surfaces as "Locking an LPA that has
					 * already been locked!".
					 *
					 * Ported from commit 2f38e9a1eeea. */
					if (self->block_manager->CanExecuteGcWl(transaction->address)
						&& pbke->Blocks[transaction->address.BlockID].Erase_transaction == nullptr) {
						NVM::FlashMemory::PhysicalPageAddress gc_wl_candidate_address(transaction->address);
						gc_wl_candidate_address.PageID = 0;
						BlockPoolSlotType* block = &pbke->Blocks[transaction->address.BlockID];
						/* The postponed execution takes the barrier now that every in-flight user
						 * program on this block has completed (see
						 * GCAndWLUnitPageLevel::CheckGcRequired). */
						self->address_mapping_unit->SetBarrierForAccessingPhysicalBlock(gc_wl_candidate_address);
						/* M2.5 Checkpoint 4.  This postponed-execution path is shared,
						 * generic machinery that was not written with a block mode in
						 * mind -- it is reached for a deferred fold-back episode exactly
						 * as it always was for a deferred native one, distinguished
						 * here purely by the block's own Mode so the two are never
						 * conflated into one counter. */
						const bool is_pslc_victim = (block->Mode == BlockDensityMode::PSLC);
						if (is_pslc_victim) {
							self->device_stats_.Total_foldback_victims++;
						} else {
							self->device_stats_.Total_gc_executions++;
						}
						self->tsu->PrepareForTransactionSubmit();
						NVMTransactionFlashER* gc_wl_erase_tr = new NVMTransactionFlashER(Transaction_Source_Type::GC_WL, block->Stream_id, gc_wl_candidate_address);

						//If there are some valid pages in block, then prepare flash transactions for page movement
						if (block->Current_page_write_index - block->Invalid_page_count > 0) {
							//address_mapping_unit->Lock_physical_block_for_gc(gc_candidate_address);//Lock the block, so no user request can intervene while the GC is progressing
							NVMTransactionFlashRD* gc_wl_read = nullptr;
							NVMTransactionFlashWR* gc_wl_write = nullptr;
							FDPPlacementIdentifierType fdpInfo(block->reclaimGroupId, block->reclaimUnitId);
							/* M2.5 Checkpoint 4.  pageID here is the LOGICAL write index;
							 * a PSLC block's physical page is strided (§2.2a), a native
							 * block's is not (stride 1, so this is unchanged for every
							 * pre-Checkpoint-4 block). */
							for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
								const flash_page_ID_type physical_page_id = is_pslc_victim
									? PslcCapacity::PhysicalPageIdForLogicalWrite(pageID, BlockDensityMode::PSLC, self->block_manager->GetFlashTechnology())
									: pageID;
								if (self->block_manager->IsPageValid(block, physical_page_id)) {
									/* Same attribution as the immediate path in
									 * GCAndWLUnitPageLevel::CheckGcRequired: the handle of the
									 * block being cleaned. This is the postponed execution of
									 * that same GC, so the two must agree. */
									if (is_pslc_victim) {
										self->device_stats_.RecordFoldbackPageCopyIssued();
									} else {
										self->device_stats_.RecordGcPageCopy(block->reclaimUnitId);
									}
									gc_wl_candidate_address.PageID = physical_page_id;

									if (self->use_copyback) {
										gc_wl_write = new NVMTransactionFlashWR(
											Transaction_Source_Type::GC_WL,
											block->Stream_id,
											self->sector_no_per_page * SECTOR_SIZE_IN_BYTE,
											NO_LPA,
											self->address_mapping_unit->addressToPpa(gc_wl_candidate_address),
											nullptr,
											fdpInfo,
											0,
											nullptr,
											0,
											INVALID_TIME_STAMP);
										gc_wl_write->ExecutionMode = WriteExecutionModeType::COPYBACK;
										self->tsu->SubmitTransaction(gc_wl_write);
									} else {
										gc_wl_read = new NVMTransactionFlashRD(Transaction_Source_Type::GC_WL, block->Stream_id, self->sector_no_per_page * SECTOR_SIZE_IN_BYTE,
											NO_LPA, self->address_mapping_unit->addressToPpa(gc_wl_candidate_address), gc_wl_candidate_address, nullptr, 0, nullptr, 0, INVALID_TIME_STAMP);
										gc_wl_write = new NVMTransactionFlashWR(
											Transaction_Source_Type::GC_WL,
											block->Stream_id,
											self->sector_no_per_page * SECTOR_SIZE_IN_BYTE,
											NO_LPA,
											NO_PPA,
											gc_wl_candidate_address,
											nullptr,
											fdpInfo,
											0,
											gc_wl_read,
											0,
											INVALID_TIME_STAMP);
										gc_wl_write->ExecutionMode = WriteExecutionModeType::SIMPLE;
										gc_wl_write->RelatedErase = gc_wl_erase_tr;
										gc_wl_read->RelatedWrite = gc_wl_write;
										self->tsu->SubmitTransaction(gc_wl_read);//Only the read transaction would be submitted. The Write transaction is submitted when the read transaction is finished and the LPA of the target page is determined
									}
									gc_wl_erase_tr->Page_movement_activities.push_back(gc_wl_write);
								}
							}
						}
						block->Erase_transaction = gc_wl_erase_tr;
						if (gc_wl_erase_tr->Page_movement_activities.size() == 0) {
							self->tsu->SubmitTransaction(gc_wl_erase_tr);
						}
						self->tsu->Schedule();
					}
				}

				return;
			case Transaction_Source_Type::GC_WL:
				/* Exhaustiveness only -- GC_WL already fell through to the
				 * switch below unconditionally (no case existed for it), and
				 * this explicit `break` preserves that exact behavior. */
				break;
		}

		switch (transaction->type) {
			case Transaction_Type::READ:
			{
				PPA_type ppa;
				MPPN_type mppa;
				page_status_type page_status_bitmap;
				if (pbke->Blocks[transaction->address.BlockID].Holds_mapping_data) {
					self->address_mapping_unit->GetTranslationMappingInfoForGc(transaction->Stream_id, (MVPN_type)transaction->LPA, mppa, page_status_bitmap);
					//There has been no write on the page since GC start, and it is still valid
					if (mppa == transaction->PPA) {
						self->tsu->PrepareForTransactionSubmit();
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->write_sectors_bitmap = FULL_PROGRAMMED_PAGE;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->LPA = transaction->LPA;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->fdpPlacementIdentifier.reclaimGroupIdentifier = pbke->Blocks[transaction->address.BlockID].reclaimGroupId;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->fdpPlacementIdentifier.placementHandle = pbke->Blocks[transaction->address.BlockID].reclaimUnitId;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->RelatedRead = nullptr;
						self->address_mapping_unit->AllocateNewPageForGc(
							((NVMTransactionFlashRD*)transaction)->RelatedWrite,
							pbke->Blocks[transaction->address.BlockID].Holds_mapping_data);
						self->tsu->SubmitTransaction(((NVMTransactionFlashRD*)transaction)->RelatedWrite);
						self->tsu->Schedule();
					} else {
						PRINT_ERROR("Inconsistency found when moving a page for GC/WL!")
					}
				} else {
					self->address_mapping_unit->GetDataMappingInfoForGc(transaction->Stream_id, transaction->LPA, ppa, page_status_bitmap);
					
					//There has been no write on the page since GC start, and it is still valid
					if (ppa == transaction->PPA) {
						self->tsu->PrepareForTransactionSubmit();
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->write_sectors_bitmap = page_status_bitmap;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->LPA = transaction->LPA;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->fdpPlacementIdentifier.reclaimGroupIdentifier = pbke->Blocks[transaction->address.BlockID].reclaimGroupId;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->fdpPlacementIdentifier.placementHandle = pbke->Blocks[transaction->address.BlockID].reclaimUnitId;
						((NVMTransactionFlashRD*)transaction)->RelatedWrite->RelatedRead = nullptr;
						self->address_mapping_unit->AllocateNewPageForGc(
							((NVMTransactionFlashRD*)transaction)->RelatedWrite,
							pbke->Blocks[transaction->address.BlockID].Holds_mapping_data);
						self->tsu->SubmitTransaction(((NVMTransactionFlashRD*)transaction)->RelatedWrite);
						self->tsu->Schedule();
					} else {
						PRINT_ERROR("Inconsistency found when moving a page for GC/WL!")
					}
				}
				break;
			}
			case Transaction_Type::WRITE:
				/* The copy's program has executed, so it no longer holds its destination block
				 * (see FlashBlockManager*::AllocateBlockPageForGcWrite, which counts it in).
				 * Ported from commit baad989917a0. */
				self->block_manager->ProgramTransactionServiced(transaction->address);
				/* M2.5 Checkpoint 4 (Stage 9).  The destination write's own
				 * address is a native block (fold-back's destination is always
				 * native -- Mode is never PSLC here); the SOURCE block, whose
				 * erase this write is one of the movement activities for, is
				 * what identifies a fold-back copy. Recorded at completion,
				 * the materially later point from RecordFoldbackPageCopyIssued's
				 * own at-submission timing (see Stats.h), which is why the two
				 * live in different places rather than one shared helper. */
				if (pbke->Blocks[((NVMTransactionFlashWR*)transaction)->RelatedErase->address.BlockID].Mode == BlockDensityMode::PSLC) {
					self->device_stats_.Total_foldback_pages_written++;
					if (self->device_stats_.Current_foldback_pages_in_flight > 0) {
						self->device_stats_.Current_foldback_pages_in_flight--;
					}
				}
				if (pbke->Blocks[((NVMTransactionFlashWR*)transaction)->RelatedErase->address.BlockID].Holds_mapping_data) {
					self->address_mapping_unit->RemoveBarrierForAccessingMvpn(transaction->Stream_id, (MVPN_type)transaction->LPA);
					DEBUG(Simulator->Time() << ": MVPN=" << (MVPN_type)transaction->LPA << " unlocked!!");
				} else {
					self->address_mapping_unit->RemoveBarrierForAccessingLpa(transaction->Stream_id, transaction->LPA);
					DEBUG(Simulator->Time() << ": LPA=" << (MVPN_type)transaction->LPA << " unlocked!!");
				}
				pbke->Blocks[((NVMTransactionFlashWR*)transaction)->RelatedErase->address.BlockID].Erase_transaction->Page_movement_activities.remove((NVMTransactionFlashWR*)transaction);
				if (pbke->Blocks[((NVMTransactionFlashWR*)transaction)->RelatedErase->address.BlockID].Erase_transaction->Page_movement_activities.size() == 0) {
					self->tsu->PrepareForTransactionSubmit();
					self->tsu->SubmitTransaction(pbke->Blocks[((NVMTransactionFlashWR*)transaction)->RelatedErase->address.BlockID].Erase_transaction);
					self->tsu->Schedule();
				}
				break;
			case Transaction_Type::ERASE:
				{
					/* N-44, guard 3 of 3 -- defence in depth, not the repair.
					 * This was `erase(find(...))` with no end() check.  When two
					 * erases existed for one block the set held a single entry, the
					 * first completion removed it, and the second called
					 * erase(end()) -- undefined, and in practice a walk off the tree
					 * sentinel that faulted at address 0x1 rather than reporting
					 * anything.  After the two guards above this must never be
					 * reached; if it is, the bookkeeping is wrong and that is a
					 * defect, so it says so instead of continuing. */
					const std::set<flash_block_ID_type>::iterator ongoing_erase =
						pbke->Ongoing_erase_operations.find(transaction->address.BlockID);
					if (ongoing_erase == pbke->Ongoing_erase_operations.end()) {
						PRINT_ERROR("An erase completed on block " << transaction->address.BlockID
							<< " of plane (" << transaction->address.ChannelID << ","
							<< transaction->address.ChipID << "," << transaction->address.DieID << ","
							<< transaction->address.PlaneID << "), but no erase was recorded as being "
							<< "in flight on it. Either the erase was never registered or a second "
							<< "completion arrived for one that had already finished; both mean the "
							<< "garbage-collection bookkeeping no longer describes the device.")
					}
					pbke->Ongoing_erase_operations.erase(ongoing_erase);
				}
				/* M2.5 Checkpoint 4 (Stage 6/7/9).  Mode survives Erase() (confirmed
				 * in the Checkpoint 2 audit -- see BlockPoolSlotType::Erase()), so
				 * this read is still valid after AddErasedBlockToPool returns, and
				 * is read here, before that call, purely so the comment reads in
				 * the order these facts were established rather than because the
				 * ordering is load-bearing. */
				{
					const bool was_pslc_victim = (pbke->Blocks[transaction->address.BlockID].Mode == BlockDensityMode::PSLC);
					self->block_manager->AddErasedBlockToPool(transaction->address);
					self->block_manager->GCWLFinished(transaction->address);
					if (was_pslc_victim) {
						self->device_stats_.Total_pslc_blocks_reclaimed++;
						self->device_stats_.Total_pslc_erase_count++;
						// Stage 7: reclaiming a block may have brought occupancy down
						// to (or below) the low watermark -- re-check immediately
						// rather than waiting for the next pSLC write, so admission
						// reopens as soon as it safely can.
						const unsigned int occupancy = self->block_manager->PslcOccupancyPercent(transaction->address);
						if (pbke->PslcAdmissionClosedByHysteresis && occupancy <= self->block_manager->GetPslcFoldLowWatermarkPercent()) {
							pbke->PslcAdmissionClosedByHysteresis = false;
						}
					}
				}
				// Correctness closure (M2.5 autonomous fold-back progress):
				// re-arm fold-back scheduling right here, at erase
				// completion, instead of waiting for the next host write to
				// trigger it (Stage 7's only prior trigger). This single
				// call site covers, at once, the event-driven re-trigger
				// points Sec 4.6 lists as required for forward progress: a
				// migration completing and a pSLC block being reclaimed are
				// this event when the erase was a fold-back victim; a native
				// reservation becoming available is this event for EITHER
				// erase (a native erase frees Free_block_pool capacity that
				// may unblock a previously reservation-denied episode); a
				// blocking NAND operation completing IS this event (an
				// erase); admission/reclamation state changing was just
				// handled above. Safe unconditionally -- CheckFoldbackRequired
				// itself no-ops immediately if pSLC is disabled, and this is
				// the same "call a trigger function from inside the erase
				// branch of this same handler" pattern CheckGcRequired below
				// already uses for native GC. No infinite zero-time loop: a
				// call either finds no eligible/feasible victim and returns
				// immediately with no new event scheduled, or submits real
				// NAND operations whose own completion is what re-enters
				// here next, always at a strictly later simulated time.
				self->CheckFoldbackRequired(transaction->address);
				if (self->checkStaticWlRequired(transaction->address)) {
					self->runStaticWearleveling(transaction->address);
				}
				self->address_mapping_unit->StartServicingWritesForOverfullPlane(transaction->address);//Must be inovked after above statements since it may lead to flash page consumption for waiting program transactions

				/* StopServicingWrites alone used to gate this: once the plane's pool
				 * recovered past max_ongoing_gc_reqs_per_plane, CheckGcRequired stopped
				 * being called here at all. The drain just above can still leave a
				 * transaction parked (a FIFO stop-on-first-failure, or a read still
				 * facing a barrier), and an erase completing on this exact plane is the
				 * only event that will ever call StartServicingWritesForOverfullPlane
				 * for it again -- so CheckGcRequired must still be reached whenever the
				 * overfull queues are non-empty, even once the pool looks comfortable. */
				if (self->StopServicingWrites(transaction->address)
					|| self->address_mapping_unit->HasOverfullPendingTransactions(transaction->address)) {
					self->CheckGcRequired(pbke->getFreeBlockPoolSize(), transaction->address);
				}
				break;
			case Transaction_Type::UNKOWN:
				/* Exhaustiveness only -- confirmed (full-codebase grep)
				 * that Transaction_Type::UNKOWN is never actually assigned
				 * to any transaction anywhere in this codebase, so this
				 * case is unreachable; it previously had no case and no
				 * default, i.e. no-op, which this preserves exactly. */
				break;
			} //switch (transaction->type)
	}

	void GCAndWLUnitBase::StartSimulation()
	{
	}

	void GCAndWLUnitBase::ValidateSimulationConfig()
	{
	}

	void GCAndWLUnitBase::ExecuteSimulatorEvent(MQSimEngine::SimEvent*)
	{
	}

	GC_Block_Selection_Policy_Type GCAndWLUnitBase::GetGcPolicy()
	{
		return block_selection_policy;
	}

	unsigned int GCAndWLUnitBase::GetGCPolicySpecificParameter()
	{
		switch (block_selection_policy) {
			case GC_Block_Selection_Policy_Type::RGA:
				return rga_set_size;
			case GC_Block_Selection_Policy_Type::RANDOM_PP:
				return random_pp_threshold;
			case GC_Block_Selection_Policy_Type::GREEDY:
			case GC_Block_Selection_Policy_Type::RANDOM:
			case GC_Block_Selection_Policy_Type::RANDOM_P:
			case GC_Block_Selection_Policy_Type::FIFO:
				/* Exhaustiveness only -- none of these policies has its
				 * own specific parameter, so they already fell through to
				 * the same `return 0` below; this preserves that exactly. */
				break;
		}

		return 0;
	}

	unsigned int GCAndWLUnitBase::GetMinimumNumberOfFreeBlocksBeforeGC()
	{
		return block_pool_gc_threshold;
		/*if (preemptible_gc_enabled)
			return block_pool_gc_hard_threshold;
		else return block_pool_gc_threshold;*/
	}

	bool GCAndWLUnitBase::UseDynamicWearleveling()
	{
		return dynamic_wearleveling_enabled;
	}

	inline bool GCAndWLUnitBase::UseStaticWearleveling()
	{
		return static_wearleveling_enabled;
	}
	
	bool GCAndWLUnitBase::StopServicingWrites(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		return block_manager->GetPoolSize(plane_address) < max_ongoing_gc_reqs_per_plane;
	}

	bool GCAndWLUnitBase::isSafeGcWlCandidate(const PlaneBookKeepingType* plane_record, const flash_block_ID_type gc_wl_candidate_block_id)
	{
		//The block shouldn't be a current write frontier

		if (plane_record->AllocationGroupCount == 0)
		{
			PRINT_ERROR("Invalid condition in the plane book keeping class. The number of allocation groups is not set.");
		}

		for (unsigned int i = 0; i < plane_record->AllocationGroupCount; i++)
		{
			if (plane_record->Data_wf[i] == (&plane_record->Blocks[gc_wl_candidate_block_id])
				|| plane_record->GC_wf[i] == (&plane_record->Blocks[gc_wl_candidate_block_id])
				|| plane_record->Translation_wf[i] == (&plane_record->Blocks[gc_wl_candidate_block_id]))
				return false;
		}

		//The block shouldn't have an ongoing program request (all pages must already be written)
		if (plane_record->Blocks[gc_wl_candidate_block_id].Ongoing_user_program_count > 0) {
			return false;
		}

		if (plane_record->Blocks[gc_wl_candidate_block_id].Has_ongoing_gc_wl) {
			return false;
		}

		/* M2.3 Checkpoint 2.  Defensive exclusion, audited and added per the
		 * checkpoint's own Step 5: no live allocation path places a block
		 * into PSLC mode yet, so this exclusion is not reachable from any
		 * existing configuration today -- but native GC/WL victim selection
		 * has no mode concept at all otherwise, and would, with nothing
		 * else guarding it, happily select a PSLC-mode block as a native
		 * victim the moment one ever exists (a later checkpoint's own
		 * reclamation is explicitly a SEPARATE, GREEDY-only victim-selection
		 * domain -- see docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §6.1 --
		 * not this one). */
		if (plane_record->Blocks[gc_wl_candidate_block_id].Mode == BlockDensityMode::PSLC) {
			return false;
		}

		return true;
	}

	bool GCAndWLUnitBase::HasEligibleGcVictim(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		PlaneBookKeepingType* pbke = &(block_manager->plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID]);
		for (flash_block_ID_type block_id = 0; block_id < block_no_per_plane; block_id++) {
			if (pbke->Blocks[block_id].Current_page_write_index == pages_no_per_block
				&& pbke->Blocks[block_id].Invalid_page_count > 0
				&& isSafeGcWlCandidate(pbke, block_id)) {
				return true;
			}
		}
		return false;
	}

	bool GCAndWLUnitBase::isSafeFoldbackCandidate(const PlaneBookKeepingType* plane_record, const flash_block_ID_type candidate_block_id)
	{
		// The mirror image of isSafeGcWlCandidate's own exclusion: only a
		// PSLC-mode block may be a fold-back victim.
		if (plane_record->Blocks[candidate_block_id].Mode != BlockDensityMode::PSLC) {
			return false;
		}

		// The block shouldn't be a stream's current pSLC write frontier.
		if (plane_record->PSLC_Data_wf != nullptr) {
			for (unsigned int i = 0; i < plane_record->AllocationGroupCount; i++) {
				if (plane_record->PSLC_Data_wf[i] == &plane_record->Blocks[candidate_block_id]) {
					return false;
				}
			}
		}

		// The block shouldn't have an ongoing program request (all pages must
		// already be written) -- the identical check isSafeGcWlCandidate makes
		// for a native block, and for the identical reason: a page whose LPA
		// has not yet reached the chip cannot be locked or read correctly yet.
		if (plane_record->Blocks[candidate_block_id].Ongoing_user_program_count > 0) {
			return false;
		}

		// No GC/WL episode of its own already running -- shared with native
		// GC/WL via the SAME flag, so a block already claimed by either domain
		// can never be claimed by the other too.
		if (plane_record->Blocks[candidate_block_id].Has_ongoing_gc_wl) {
			return false;
		}

		return true;
	}

	bool GCAndWLUnitBase::isStaticWlVictimEligible(const PlaneBookKeepingType* plane_record, const flash_block_ID_type candidate_block_id)
	{
		/* CONDITION A -- no free page left in the block.  Static wear levelling exists to
		 * move cold DATA off a lightly erased block; a block that is still being filled,
		 * or that has never been written at all, carries nothing to move and taking it
		 * accomplishes nothing.  Asked of the block manager, whose pagesPerBlock is the
		 * capacity this block's own bookkeeping was built from.  Cheapest of the three and
		 * the one that rejects the free pool, so it goes first. */
		if (!block_manager->IsBlockFullyWritten(&plane_record->Blocks[candidate_block_id])) {
			return false;
		}

		/* CONDITION C, part 1 -- an erase is already in flight for this block.
		 * `Ongoing_erase_operations` is the authority for that question; it is the
		 * structure the erase completion consumes, and the same one the commit-time guard
		 * below re-reads.  See N-44 for what a second erase on one block did. */
		if (plane_record->Ongoing_erase_operations.find(candidate_block_id) != plane_record->Ongoing_erase_operations.end()) {
			return false;
		}

		/* CONDITION B, and the rest of CONDITION C -- the block is not a write frontier of
		 * ANY allocation group (isSafeGcWlCandidate walks all AllocationGroupCount of
		 * Data_wf, GC_wf and Translation_wf, so multiple streams, FDP reclaim units and
		 * the double write frontier are all covered), has no ongoing user program, and has
		 * no GC/WL episode of its own already running.  Reused, not reimplemented, so
		 * selection and safety cannot disagree. */
		return isSafeGcWlCandidate(plane_record, candidate_block_id);
	}

	inline bool GCAndWLUnitBase::checkStaticWlRequired(const NVM::FlashMemory::PhysicalPageAddress plane_address)
	{
		if (block_manager->GetType() == BlockAllocationSchemeType::ZNS) {
			return false;
		}
		return static_wearleveling_enabled && (block_manager->GetMinMaxEraseDifference(plane_address) >= static_wearleveling_threshold);
	}

	void GCAndWLUnitBase::runStaticWearleveling(const NVM::FlashMemory::PhysicalPageAddress plane_address)
	{
		PlaneBookKeepingType* pbke = block_manager->GetPlaneBookkeepingEntry(plane_address);

		/* The victim is the LEAST ERASED BLOCK THAT CAN ACTUALLY BE MIGRATED, not the
		 * least erased block of the plane.  This used to ask for the latter and then test
		 * it: `GetColdestBlockId` minimises over every block including the free pool and
		 * the write frontiers, so while any block of the plane had never been erased that
		 * block was the answer -- unwritten, holding nothing, and rejected.  Measured on
		 * the shipped gc_pressure fixture at threshold 1: 152 triggers, 152 selections,
		 * 152 rejections, all of them unwritten write frontiers, no execution ever.  A
		 * colder-looking block that cannot be taken must not hide the eligible blocks
		 * behind it.
		 *
		 * Eligibility is applied inside the scan, so the plane is walked once and the
		 * minimum is taken over the eligible blocks only.  No retry loop and no second
		 * selection: a block this predicate rejects is never the answer.  The threshold
		 * policy, the erase-spread metric and the migration that follows are untouched --
		 * only which block they are handed changes. */
		flash_block_ID_type wl_candidate_block_id = 0;
		if (!block_manager->GetColdestEligibleBlockId(plane_address,
			[this, pbke](flash_block_ID_type candidate) { return isStaticWlVictimEligible(pbke, candidate); },
			wl_candidate_block_id)) {
			/* No block of this plane can be migrated right now.  The existing
			 * no-candidate outcome: return, having changed nothing, and let the next
			 * erase completion ask again. */
			return;
		}

		/* Re-run as a commit-time check.  Selection has already applied it, so this cannot
		 * fire today; it is kept because it guards the block that is about to be marked
		 * and erased, and a guard at the point of commitment must not depend on how the
		 * candidate was chosen. */
		if (!isSafeGcWlCandidate(pbke, wl_candidate_block_id)) {
			return;
		}

		NVM::FlashMemory::PhysicalPageAddress wl_candidate_address(plane_address);
		wl_candidate_address.BlockID = wl_candidate_block_id;
		BlockPoolSlotType* block = &pbke->Blocks[wl_candidate_block_id];

		/* N-44, guard 2 of 3.  A block whose erase is already in flight is not a
		 * candidate.  `Ongoing_erase_operations` is the authority for that
		 * question: it is the structure the erase completion below consumes, and
		 * the only one that answers "is an erase outstanding on this block right
		 * now".  `Has_ongoing_gc_wl` covers the whole GC/WL episode including the
		 * page-movement phase before any erase exists, so it is the broader flag
		 * and not the one this decision turns on.
		 *
		 * The immediate garbage-collection path has carried this same check since
		 * before the defect -- see GCAndWLUnitPageLevel::CheckGcRequired, whose
		 * comment calls it "This should never happen, but we check it here for
		 * safty".  Static wear levelling never had it, which is what let a second
		 * erase be created for a block that already had one. */
		if (pbke->Ongoing_erase_operations.find(wl_candidate_block_id) != pbke->Ongoing_erase_operations.end()) {
			return;
		}

		/* N-44, guard 1 of 3 -- the root cause.  This used to pass
		 * `wl_candidate_block_id`, a bare flash_block_ID_type, to a function that
		 * takes a PhysicalPageAddress.  PhysicalPageAddress's constructor has all
		 * default parameters and is not explicit, so the integer was silently
		 * converted into an address whose CHANNEL id was the block id and whose
		 * block id was zero.  The ongoing-GC mark therefore landed on the wrong
		 * block of the wrong plane, the real candidate stayed unmarked, and the
		 * eligibility test above it could not see that a GC/WL episode was already
		 * running on it.  The candidate's actual address is right here; use it. */
		block_manager->GCWLStarted(wl_candidate_address);
		pbke->Ongoing_erase_operations.insert(wl_candidate_block_id);
		if (block_manager->CanExecuteGcWl(wl_candidate_address)) {//If there are ongoing requests targeting the candidate block, the gc execution should be postponed
			//Barrier only at execution -- see GCAndWLUnitPageLevel::CheckGcRequired for why.
			address_mapping_unit->SetBarrierForAccessingPhysicalBlock(wl_candidate_address);//Lock the block, so no user request can intervene while the GC is progressing
			device_stats_.Total_wl_executions++;
			tsu->PrepareForTransactionSubmit();

			NVMTransactionFlashER* wl_erase_tr = new NVMTransactionFlashER(Transaction_Source_Type::GC_WL, pbke->Blocks[wl_candidate_block_id].Stream_id, wl_candidate_address);
			if (block->Current_page_write_index - block->Invalid_page_count > 0) {//If there are some valid pages in block, then prepare flash transactions for page movement
				NVMTransactionFlashRD* wl_read = nullptr;
				NVMTransactionFlashWR* wl_write = nullptr;
				FDPPlacementIdentifierType fdpInfo(block->reclaimGroupId, block->reclaimUnitId);
				for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
					if (block_manager->IsPageValid(block, pageID)) {
						/* This loop is a verbatim structural mirror
						 * of GCAndWLUnitBase::ExecuteSimulatorEvent's own GC
						 * page-movement loop a few hundred lines above (same
						 * `IsPageValid` guard, same per-page iteration, same
						 * placement immediately before the read/write
						 * transaction that performs the move) -- the one
						 * difference is that this bare expression statement
						 * read the WRONG counter (Total_page_movements_for_gc,
						 * a GC counter, inside the WEAR-LEVELING loop) and,
						 * being a read with no assignment, had no effect at
						 * all (-Wunused-value). Total_page_movements_for_wl
						 * had no increment site anywhere in this codebase.
						 * Given once per valid page here, with no FDP
						 * per-reclaim-unit-handle breakdown (unlike GC's own
						 * RecordGcPageCopy/GC_page_copies_per_ruh) since no
						 * WL-equivalent per-RUH breakdown is exported
						 * anywhere in the tree. Checked and confirmed this is
						 * the ONLY exported statistic this counter feeds
						 * (FTL::ReportResultsInXML's Average_Page_Movement_
						 * For_WL, the sole reader of Total_page_movements_
						 * for_wl in the whole tree) -- no write-amplification
						 * calculation and no other GC accounting reads it, so
						 * this correction is isolated to that one field. */
						device_stats_.Total_page_movements_for_wl++;
						wl_candidate_address.PageID = pageID;

						if (use_copyback) {
							wl_write = new NVMTransactionFlashWR(
								Transaction_Source_Type::GC_WL,
								block->Stream_id,
								sector_no_per_page * SECTOR_SIZE_IN_BYTE,
								NO_LPA,
								address_mapping_unit->addressToPpa(wl_candidate_address),
								nullptr,
								fdpInfo,
								0,
								nullptr,
								0,
								INVALID_TIME_STAMP);
							wl_write->ExecutionMode = WriteExecutionModeType::COPYBACK;
							tsu->SubmitTransaction(wl_write);
						} else {
							wl_read = new NVMTransactionFlashRD(Transaction_Source_Type::GC_WL, block->Stream_id, sector_no_per_page * SECTOR_SIZE_IN_BYTE,
								NO_LPA, address_mapping_unit->addressToPpa(wl_candidate_address), wl_candidate_address, nullptr, 0, nullptr, 0, INVALID_TIME_STAMP);
							wl_write = new NVMTransactionFlashWR(
								Transaction_Source_Type::GC_WL,
								block->Stream_id,
								sector_no_per_page * SECTOR_SIZE_IN_BYTE,
								NO_LPA,
								NO_PPA,
								wl_candidate_address,
								nullptr,
								fdpInfo,
								0,
								wl_read,
								0,
								INVALID_TIME_STAMP);
							wl_write->ExecutionMode = WriteExecutionModeType::SIMPLE;
							wl_write->RelatedErase = wl_erase_tr;
							wl_read->RelatedWrite = wl_write;
							tsu->SubmitTransaction(wl_read);//Only the read transaction would be submitted. The Write transaction is submitted when the read transaction is finished and the LPA of the target page is determined
						}
						wl_erase_tr->Page_movement_activities.push_back(wl_write);
					}
				}
			}

			if (wl_erase_tr->Page_movement_activities.size() == 0) {
				tsu->SubmitTransaction(wl_erase_tr);
			}
			block->Erase_transaction = wl_erase_tr;

			tsu->Schedule();
		}
	}

	/* M2.5 Checkpoint 4 (Stages 2/3/7).  See the declaration's own comment for
	 * the overall design. This function OWNS: the hysteresis latch (opening/
	 * closing admission at the low/high watermark), isolated GREEDY victim
	 * selection within the pSLC pool, and the native-destination reservation
	 * check that gates whether a found victim is actually admitted this call.
	 * It does NOT own allocation, read/write dispatch beyond submitting the
	 * initial reads, or mapping updates -- those are the EXISTING GC/WL
	 * mechanism, reused unchanged via Transaction_Source_Type::GC_WL and the
	 * read-completion branch of handleTransactionServicedSignalFromPHY below,
	 * which calls AllocateNewPageForGc exactly as it already does for native
	 * GC/WL (native destination, unconditionally -- Checkpoint 3 never
	 * touched that call's own is_for_gc=true branch). */
	void GCAndWLUnitBase::CheckFoldbackRequired(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		if (!block_manager->PslcEnabled()) {
			return;
		}

		PlaneBookKeepingType* pbke = block_manager->GetPlaneBookkeepingEntry(plane_address);

		/* Stage 7 -- the hysteresis latch itself. Opening and closing are both
		 * tested every call (not just one or the other) so a single call can
		 * correctly re-open admission immediately after a reclamation that
		 * happens to land it at or below the low watermark, with no separate
		 * "did we just reclaim" signal needed. The low-watermark check comes
		 * first: a configuration where high <= low (rejected at configuration
		 * validation, but not re-validated here) would otherwise toggle
		 * unpredictably -- checking low first means such a configuration
		 * degenerates to "never closes", a safe direction, not an oscillation. */
		const unsigned int occupancy = block_manager->PslcOccupancyPercent(plane_address);
		if (occupancy > device_stats_.Max_pslc_occupancy_percent) {
			device_stats_.Max_pslc_occupancy_percent = occupancy;
		}
		if (pbke->PslcAdmissionClosedByHysteresis && occupancy <= block_manager->GetPslcFoldLowWatermarkPercent()) {
			pbke->PslcAdmissionClosedByHysteresis = false;
		}
		if (occupancy >= block_manager->GetPslcFoldHighWatermarkPercent()) {
			pbke->PslcAdmissionClosedByHysteresis = true;
		}

		/* Correctness closure (M2.5 reclamation-stall fix). Contract Sec 4.3:
		 * occupancy at or above the high watermark triggers CONTINUOUS
		 * fold-back until occupancy reaches the low watermark -- NOT until
		 * the pool is fully drained. New victim selection is therefore
		 * gated on the SAME flag just updated above: once occupancy reaches
		 * the low watermark the flag clears and this call correctly goes
		 * idle (no victim selected) until occupancy climbs back to the high
		 * watermark. This is not circular -- the flag was brought up to
		 * date for THIS call immediately above, so this is a plain "act on
		 * already-current state", not a feedback loop. (Contract Sec 4.3
		 * point 2, the idle-time secondary trigger, is intentionally not
		 * implemented here -- pSLC_Idle_Fold_Enabled is parsed but never
		 * consulted; out of scope for this closure, tracked as a separate
		 * gap.)
		 *
		 * M2.7 Checkpoint E liveness fix. The watermark comparison above
		 * assumes occupancy only falls because fold-back itself reclaimed a
		 * block -- true for FlashBlockManagerMultiStream's own, already-
		 * qualified M2.5 workloads, but not in general: an ordinary host
		 * overwrite of an LPA currently mapped to a pSLC page invalidates
		 * that page too, lowering PslcOccupancyPercent with no block ever
		 * reclaimed. Reproduced directly (5+ concurrent FDP RUHs sharing one
		 * plane's pSLC pool, production CLI binary, real block state):
		 * occupancy can drift down across the low watermark purely from this
		 * overwrite traffic while PSLC_Free_block_pool stays at exactly zero
		 * (confirmed via a one-shot instrumented build -- "reopen" fired at
		 * occ==low_wm with freepool==0). The flag above then clears and this
		 * function returns on every subsequent call for the rest of the run
		 * (re-closing needs occupancy to climb back to the high watermark,
		 * which needs fresh pSLC admission, which needs a free block this
		 * pool will now never produce) -- a permanent fold-back stall with
		 * PSLC_Blocks_Reclaimed pinned at 0 and every later write bypassing
		 * to native, exactly the "bypasses indefinitely without reclaiming
		 * eligible pSLC blocks" condition Checkpoint E's own task explicitly
		 * says must not be classified as healthy. Not reproduced at <=3
		 * concurrent RUHs on the same fixture: the pool there fills slowly
		 * enough that a real reclaim lands before any overwrite-driven
		 * occupancy decline can clear the flag first, so the pool gains a
		 * free block before the latch would otherwise close the window.
		 *
		 * Fix, narrowly scoped to the one state this contract never
		 * anticipated: a fully exhausted pool (zero free pSLC blocks) that
		 * has reclaimed nothing. The hysteresis flag still gates every
		 * other case exactly as before -- only when the pool is completely
		 * out of free blocks does victim search proceed regardless of what
		 * the (here, misleading) flag says, because an exhausted pool with
		 * unreclaimed, otherwise-eligible blocks is never an acceptable
		 * idle state. Once a victim is actually found and reclaimed, the
		 * free pool is no longer empty and this clause stops firing on its
		 * own -- no new fairness algorithm, just closing the one gap in the
		 * existing one. */
		if (!pbke->PslcAdmissionClosedByHysteresis && pbke->PSLC_Free_block_pool.size() > 0) {
			/* M2.7 Checkpoint E liveness repair, part 2 (event-driven
			 * recheck). Fold-back is not required right now, so there is
			 * nothing left to await a completion for -- whatever set this
			 * flag on an earlier call no longer applies. */
			pbke->PslcFoldbackAwaitingProgramCompletion = false;
			return;
		}

		const unsigned int bits = PslcCapacity::BitsPerCell(block_manager->GetFlashTechnology());
		const unsigned int effective_cap = pages_no_per_block / bits;

		flash_block_ID_type victim_block_id = 0;
		bool found = false;
		/* M2.7 Checkpoint E liveness repair, part 2. True only when the loop
		 * below rejects a candidate that is otherwise exactly what GREEDY
		 * wants (PSLC-mode, not a write frontier, not already mid-GC/WL,
		 * fully written) for the one remaining reason that a later program
		 * completion can resolve: an outstanding program. Checked in that
		 * exact order inside the loop so a block rejected for a DIFFERENT
		 * reason (still a frontier, not yet full) never sets this -- a
		 * program completion elsewhere would not have made THAT block
		 * eligible, so no recheck should be requested on its account. */
		bool blocked_by_outstanding_program = false;
		for (flash_block_ID_type block_id = 0; block_id < block_no_per_plane; block_id++) {
			if (!isSafeFoldbackCandidate(pbke, block_id)) {
				if (pbke->Blocks[block_id].Mode == BlockDensityMode::PSLC
					&& pbke->Blocks[block_id].Current_page_write_index == effective_cap
					&& pbke->Blocks[block_id].Ongoing_user_program_count > 0) {
					bool is_frontier = false;
					if (pbke->PSLC_Data_wf != nullptr) {
						for (unsigned int i = 0; i < pbke->AllocationGroupCount; i++) {
							if (pbke->PSLC_Data_wf[i] == &pbke->Blocks[block_id]) {
								is_frontier = true;
								break;
							}
						}
					}
					if (!is_frontier) {
						blocked_by_outstanding_program = true;
					}
				}
				continue;
			}
			BlockPoolSlotType& candidate = pbke->Blocks[block_id];
			// GREEDY requires "fully written" in PSLC's own logical terms, not
			// the native pagesPerBlock -- a partially-written pSLC block is
			// its stream's live frontier and isSafeFoldbackCandidate already
			// excludes it, but this is the same "no free page" condition
			// native GREEDY checks, expressed for PSLC's effective capacity.
			if (candidate.Current_page_write_index != effective_cap) {
				continue;
			}
			// Correctness closure: a fully-written block with ZERO invalid
			// pages is still fold-back-eligible -- Contract Sec 3.4: a page
			// becomes eligible "as soon as it is durably written", with no
			// invalidation requirement; Sec 4.1 uses invalid-page count only
			// as GREEDY's ranking/tie-break metric among eligible
			// candidates, never as an eligibility gate. Excluding
			// zero-invalid blocks here was the actual root cause of the
			// previously reported reclamation stall on non-revisited data:
			// under sustained pressure where no written pSLC block has yet
			// been overwritten, this exclusion left GREEDY with no
			// candidate at all, forever, even though reclaiming any such
			// block is both eligible and would relieve real pressure.
			// Deterministic tie-break: strict greater-than means the FIRST
			// (lowest block ID) of any tied maximum wins, scanned in a fixed
			// ascending order every time -- the same convention GREEDY native
			// selection already uses.
			if (!found || candidate.Invalid_page_count > pbke->Blocks[victim_block_id].Invalid_page_count) {
				victim_block_id = block_id;
				found = true;
			}
		}
		if (!found) {
			/* M2.7 Checkpoint E liveness repair, part 2. Record whether a
			 * later program completion on this plane is the one thing that
			 * could turn this exact "nothing eligible" outcome around, so
			 * the completion-side consumer below knows whether to ask
			 * again. Left false (and never consulted again until the next
			 * trigger recomputes it) when nothing here was blocked by an
			 * outstanding program -- a completion would not help a plane
			 * whose candidates are all still frontiers or not yet full. */
			pbke->PslcFoldbackAwaitingProgramCompletion = blocked_by_outstanding_program;
			return;
		}
		// A victim was found, so whatever an earlier call recorded about
		// needing a program completion to make progress no longer applies --
		// this call's own trigger (whatever it was) already got the scan to
		// run again and it succeeded.
		pbke->PslcFoldbackAwaitingProgramCompletion = false;

		BlockPoolSlotType* block = &pbke->Blocks[victim_block_id];
		const unsigned int valid_pages = block->Current_page_write_index - block->Invalid_page_count;
		// Native blocks needed for this victim's migration, at NATIVE
		// pagesPerBlock granularity (the destination is always native -- see
		// the class comment). Ceiling: never under-reserve.
		const unsigned int blocks_needed = (valid_pages == 0) ? 0
			: (valid_pages + pages_no_per_block - 1) / pages_no_per_block;

		/* Stage 3 -- the reservation admission check itself, BEFORE any state
		 * is touched and BEFORE any LPA lock is taken ("defer the migration
		 * without holding an LPA lock"). Two independent conditions, both
		 * required:
		 *   1. A FIXED ceiling (pSLC_Foldback_Reserve_Blocks_Per_Plane) that
		 *      depends only on fold-back's own outstanding reservation count --
		 *      never on native GC's or a host write's own dynamic state. A
		 *      check that can only ever be blocked by fold-back's own past
		 *      admissions, each of which is released in bounded time (at its
		 *      own erase completion, unconditionally), cannot participate in a
		 *      circular wait: there is no OTHER subsystem it is waiting on, so
		 *      there is no cycle for a deadlock to close around.
		 *   2. The SAME real, current-state check N-61 uses for the native
		 *      pool's own admission (Free_block_pool.size() >
		 *      Ongoing_erase_operations.size()) -- defence in depth, confirming
		 *      actual native slack exists right now, independent of whether the
		 *      static config-time feasibility assumption still holds exactly.
		 * Failing either one defers: the victim is simply not marked, nothing
		 * is reserved, and the next trigger (the next pSLC write, or the next
		 * erase completion freeing a native block) tries again from scratch. */
		if (blocks_needed > 0) {
			if (pbke->FoldbackBlocksReserved + blocks_needed > block_manager->GetPslcFoldbackReserveBlocksPerPlane()) {
				device_stats_.Total_foldback_reservation_denied++;
				return;
			}
			if (pbke->Free_block_pool.size() <= pbke->Ongoing_erase_operations.size()) {
				device_stats_.Total_foldback_reservation_denied++;
				return;
			}
		}

		// Admission granted: commit the reservation and mark the episode, in
		// that order, mirroring CheckGcRequired's own GCWLStarted/
		// Ongoing_erase_operations sequencing exactly.
		pbke->FoldbackBlocksReserved += blocks_needed;
		block->FoldbackReservedBlocks = blocks_needed;
		block_manager->GCWLStarted(NVM::FlashMemory::PhysicalPageAddress(plane_address.ChannelID, plane_address.ChipID,
			plane_address.DieID, plane_address.PlaneID, victim_block_id, 0));
		pbke->Ongoing_erase_operations.insert(victim_block_id);

		NVM::FlashMemory::PhysicalPageAddress victim_address(plane_address);
		victim_address.BlockID = victim_block_id;

		/* Deferred-barrier path: identical reasoning to CheckGcRequired's own
		 * (the block's in-flight user programs have not all finished yet, so
		 * reading its flash metadata now would lock pages whose LPA has not
		 * reached the chip). The postponed-execution branch of
		 * handleTransactionServicedSignalFromPHY below already handles ANY
		 * block generically -- it was not written with a mode in mind at all --
		 * so no new code is needed for this case; it already resumes the
		 * episode once CanExecuteGcWl becomes true. */
		if (!block_manager->CanExecuteGcWl(victim_address)) {
			return;
		}

		address_mapping_unit->SetBarrierForAccessingPhysicalBlock(victim_address);
		device_stats_.Total_foldback_victims++;
		tsu->PrepareForTransactionSubmit();

		NVMTransactionFlashER* foldback_erase_tr = new NVMTransactionFlashER(Transaction_Source_Type::GC_WL, block->Stream_id, victim_address);
		if (valid_pages > 0) {
			FDPPlacementIdentifierType fdpInfo(block->reclaimGroupId, block->reclaimUnitId);
			for (flash_page_ID_type logical_index = 0; logical_index < block->Current_page_write_index; logical_index++) {
				const flash_page_ID_type physical_page_id = PslcCapacity::PhysicalPageIdForLogicalWrite(
					logical_index, BlockDensityMode::PSLC, block_manager->GetFlashTechnology());
				if (block_manager->IsPageValid(block, physical_page_id)) {
					device_stats_.RecordFoldbackPageCopyIssued();
					victim_address.PageID = physical_page_id;

					NVMTransactionFlashRD* foldback_read = new NVMTransactionFlashRD(Transaction_Source_Type::GC_WL,
						block->Stream_id, sector_no_per_page * SECTOR_SIZE_IN_BYTE, NO_LPA,
						address_mapping_unit->addressToPpa(victim_address), victim_address, nullptr, 0, nullptr, 0, INVALID_TIME_STAMP);
					NVMTransactionFlashWR* foldback_write = new NVMTransactionFlashWR(Transaction_Source_Type::GC_WL,
						block->Stream_id, sector_no_per_page * SECTOR_SIZE_IN_BYTE, NO_LPA, NO_PPA, victim_address,
						nullptr, fdpInfo, 0, foldback_read, 0, INVALID_TIME_STAMP);
					foldback_write->ExecutionMode = WriteExecutionModeType::SIMPLE;
					foldback_write->RelatedErase = foldback_erase_tr;
					foldback_read->RelatedWrite = foldback_write;
					tsu->SubmitTransaction(foldback_read);
					foldback_erase_tr->Page_movement_activities.push_back(foldback_write);
				}
			}
		}
		block->Erase_transaction = foldback_erase_tr;
		if (foldback_erase_tr->Page_movement_activities.size() == 0) {
			tsu->SubmitTransaction(foldback_erase_tr);
		}

		tsu->Schedule();
	}
}
