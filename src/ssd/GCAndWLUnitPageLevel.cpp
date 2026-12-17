#include <math.h>
#include <vector>
#include <set>
#include "GCAndWLUnitPageLevel.h"
#include "FlashBlockManagerBase.h"
#include "AddressMappingUnitBase.h"
#include "TSUBase.h"
#include "FTL.h"
#include <list>
#include <array>

namespace SSD_Components
{

	GCAndWLUnitPageLevel::GCAndWLUnitPageLevel(
            const sim_object_id_type& id,
            AddressMappingUnitBase* address_mapping_unit,
            FlashBlockManagerBase* block_manager,
            TSUBase* tsu,
            NVMPHYONFI* flash_controller,
            GC_Block_Selection_Policy_Type block_selection_policy,
            double gc_threshold,
            bool preemptible_gc_enabled,
            double gc_hard_threshold,
            unsigned int ChannelCount,
            unsigned int chipsPerChannel,
            unsigned int die_no_per_chip,
            unsigned int plane_no_per_die,
            unsigned int block_no_per_plane,
            unsigned int Page_no_per_block,
            unsigned int sectors_per_page,
            bool use_copyback,
            double rho,
            DeviceStats& device_stats,
            unsigned int max_ongoing_gc_reqs_per_plane,
            bool dynamic_wearleveling_enabled,
            bool static_wearleveling_enabled,
            unsigned int static_wearleveling_threshold,
            int seed)
            : GCAndWLUnitBase(
                    id,
                    address_mapping_unit,
                    block_manager,
                    tsu,
                    flash_controller,
                    block_selection_policy,
                    gc_threshold,
                    preemptible_gc_enabled,
                    gc_hard_threshold,
                    ChannelCount,
                    chipsPerChannel,
                    die_no_per_chip,
                    plane_no_per_die,
                    block_no_per_plane,
                    Page_no_per_block,
                    sectors_per_page,
                    use_copyback,
                    rho,
                    max_ongoing_gc_reqs_per_plane,
                    dynamic_wearleveling_enabled,
                    static_wearleveling_enabled,
                    static_wearleveling_threshold,
                    seed,
                    device_stats)
	{
		rga_set_size = (unsigned int)log2(block_no_per_plane);
	}

	bool GCAndWLUnitPageLevel::GCIsInUrgentMode(const NVM::FlashMemory::FlashChip* chip)
	{
		if (!preemptible_gc_enabled) {
			return true;
		}

		NVM::FlashMemory::PhysicalPageAddress addr;
		addr.ChannelID = chip->ChannelID; addr.ChipID = chip->ChipID;
		for (unsigned int die_id = 0; die_id < die_no_per_chip; die_id++) {
			for (unsigned int plane_id = 0; plane_id < plane_no_per_die; plane_id++) {
				addr.DieID = die_id; addr.PlaneID = plane_id;
				if (block_manager->GetPoolSize(addr) < block_pool_gc_hard_threshold)
					return true;
			}
		}

		return false;
	}

	void GCAndWLUnitPageLevel::CheckGcRequired(const unsigned int free_block_pool_size, const NVM::FlashMemory::PhysicalPageAddress& plane_address)
	{
		/* A write or synthetic read can be parked on this plane
		 * (AddressMappingUnitPageLevel's overfull queues) waiting for a free page that
		 * only a GC erase on THIS plane can supply -- and the only thing that ever
		 * revisits that queue is an erase completing here. If ordinary turnover lets
		 * free_block_pool_size recover above the routine threshold before that
		 * happens, this admission gate alone would never fire again for this plane,
		 * and the parked transaction would be orphaned permanently: the drain path is
		 * only reachable from a GC erase actually completing on this plane. Admitting
		 * here whenever the queue is non-empty, independent of the routine threshold,
		 * is still safe -- the F > K check below is unconditional and unchanged, so
		 * this only ever widens WHEN admission is considered, never how much it
		 * allows. */
		if (free_block_pool_size < block_pool_gc_threshold
			|| address_mapping_unit->HasOverfullPendingTransactions(plane_address)) {
			flash_block_ID_type gc_candidate_block_id = block_manager->GetColdestBlockId(plane_address);
			PlaneBookKeepingType* pbke = block_manager->GetPlaneBookkeepingEntry(plane_address);

			if (pbke->Ongoing_erase_operations.size() >= max_ongoing_gc_reqs_per_plane) {
				return;
			}

			/* N-61 -- ONE-CREDIT GC ADMISSION.
			 *
			 * Let F be this plane's free-block pool size and K the number of GC episodes
			 * already admitted -- which is exactly `Ongoing_erase_operations`, because a
			 * victim enters that set here, at selection, and leaves it only when its erase
			 * completes.  Let D be the free blocks those admitted episodes will still have
			 * to take for their remaining copies.
			 *
			 * D <= K always.  Each episode's victim is one block, so it has at most
			 * `pagesPerBlock` valid pages to copy, and all of them land on the ONE frontier
			 * its own reclaim identity selects; with `w` pages already used on that frontier
			 * the copies force floor((w + R) / P) new blocks, which over the episodes
			 * sharing a frontier is at most their count.  The bound holds for any
			 * interleaving, because it depends only on per-frontier page totals, and for
			 * eager or lazy rollover alike.
			 *
			 * So requiring F > K before admitting one more episode keeps F >= D afterwards:
			 * admission leaves F alone and raises K by one, and one more victim raises D by
			 * at most one.  No credit counter and no new state are needed -- K is already
			 * maintained, by two call sites the N-44 guards police.
			 *
			 * This is an ADMISSION rule only.  `AllocateBlockPageForGcWrite` is deliberately
			 * exempt: it consumes the very capacity K protects, and it cannot fail, because
			 * reaching it means D >= 1 and F >= D.  F < K is therefore an ordinary state
			 * during GC progress, not a violation -- the invariant is F >= D.
			 *
			 * Placed before the victim-selection switch on purpose: a denied admission must
			 * not consume RGA's random state to discover a victim it cannot admit.
			 *
			 * Measured on the 64-block FDP pressure cell: the tenth episode was admitted
			 * with F = 0 and K = 9, needing one block that did not exist, and the fatal
			 * allocation followed. */
			if (free_block_pool_size <= pbke->Ongoing_erase_operations.size()) {
				return;
			}

			switch (block_selection_policy) {
				case SSD_Components::GC_Block_Selection_Policy_Type::GREEDY://Find the set of blocks with maximum number of invalid pages and no free pages
				{
					/* Correctness closure (M2.5, found via the native-GC-vs-
					 * fold-back adversarial test). The previous version seeded
					 * gc_candidate_block_id with block 0 (or 1, if 0 had an
					 * ongoing erase) WITHOUT running it through
					 * isSafeGcWlCandidate or the fully-written check every
					 * OTHER candidate below must pass -- only a later block
					 * that strictly beat the seed's own Invalid_page_count
					 * ever replaced it. Under a small device with sustained
					 * churn this is reachable: if no fully-written block
					 * anywhere has a HIGHER invalid-page count than whatever
					 * the seed block (quite possibly the ACTIVE write
					 * frontier, invalid_page_count 0 is easy to tie) happens
					 * to report, the unsafe seed survives as the final
					 * selection. SetBarrierForAccessingPhysicalBlock then
					 * reads flash metadata for pages whose program has not
					 * yet reached the chip (exactly the hazard
					 * isSafeGcWlCandidate's own Ongoing_user_program_count
					 * check and the "not a current write frontier" check
					 * exist to prevent), producing a garbage LPA/MVPN and an
					 * out-of-bounds access. Fixed by requiring every
					 * candidate, including the first, to pass the SAME
					 * checks via a found flag -- identical in shape to
					 * GCAndWLUnitBase::CheckFoldbackRequired's own GREEDY
					 * scan immediately below this file's sibling. */
					bool found = false;
					for (flash_block_ID_type block_id = 0; block_id < block_no_per_plane; block_id++) {
						if (pbke->Blocks[block_id].Current_page_write_index != pages_no_per_block) {
							continue;
						}
						if (!isSafeGcWlCandidate(pbke, block_id)) {
							continue;
						}
						if (!found || pbke->Blocks[block_id].Invalid_page_count > pbke->Blocks[gc_candidate_block_id].Invalid_page_count) {
							gc_candidate_block_id = block_id;
							found = true;
						}
					}
					if (!found) {
						return;
					}
					break;
				}
				case SSD_Components::GC_Block_Selection_Policy_Type::RGA:
				{
					/* The sampling loop needs rga_set_size distinct safe blocks and never ends
					 * if the plane has fewer.  Count them first: with fewer, take them all;
					 * with none, defer GC like the other policies. */
					unsigned int population = 0;
					for (flash_block_ID_type block_id = 0;
						block_id < block_no_per_plane && population < rga_set_size; block_id++) {
						if (pbke->Ongoing_erase_operations.find(block_id) == pbke->Ongoing_erase_operations.end()
							&& isSafeGcWlCandidate(pbke, block_id)) {
							population++;
						}
					}
					if (population == 0) {
						return;
					}
					std::set<flash_block_ID_type> random_set;
					if (population < rga_set_size) {
						for (flash_block_ID_type block_id = 0; block_id < block_no_per_plane; block_id++) {
							if (pbke->Ongoing_erase_operations.find(block_id) == pbke->Ongoing_erase_operations.end()
								&& isSafeGcWlCandidate(pbke, block_id)) {
								random_set.insert(block_id);
							}
						}
					}
					while (random_set.size() < rga_set_size && population >= rga_set_size) {
						flash_block_ID_type block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
						if (pbke->Ongoing_erase_operations.find(block_id) == pbke->Ongoing_erase_operations.end()
							&& isSafeGcWlCandidate(pbke, block_id)) 
						{
							random_set.insert(block_id);
						}
					}
					gc_candidate_block_id = *random_set.begin();
					for(auto &block_id : random_set) {
						if (pbke->Blocks[block_id].Invalid_page_count > pbke->Blocks[gc_candidate_block_id].Invalid_page_count
							&& pbke->Blocks[block_id].Current_page_write_index == pages_no_per_block)
						{
							gc_candidate_block_id = block_id;
						}
					}
					break;
				}
				case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM:
				{
					gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					unsigned int repeat = 0;

					//A write frontier block should not be selected for garbage collection
					while (!isSafeGcWlCandidate(pbke, gc_candidate_block_id) && repeat++ < block_no_per_plane) {
						gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					}
					/* The loop above can exit with repeat ==
					 * block_no_per_plane while its own condition is STILL true
					 * -- the final draw may still fail isSafeGcWlCandidate (a
					 * write frontier, a block with an ongoing user program, a
					 * block already mid-GC/WL, or a PSLC-mode block). None of
					 * those are re-verified downstream: the only checks before
					 * GCWLStarted/Ongoing_erase_operations.insert are "already
					 * erasing" and "free or all-valid" -- neither overlaps
					 * isSafeGcWlCandidate's own four conditions. Confirmed by
					 * direct instrumentation: a block with Has_ongoing_gc_wl
					 * already true (mid-migration from an earlier episode)
					 * reached a real NVMTransactionFlashER construction here,
					 * an overlapping-GC hazard, across every seed tried. This
					 * re-check is the exact same condition the loop already
					 * retries on, re-applied once more after the loop ends,
					 * so it changes nothing on a successful exit (the
					 * condition is already false there) and only refuses --
					 * the same bounded, already-accepted idiom this function
					 * uses for every other admission gate -- on genuine
					 * exhaustion. See tests/unit/test_gc_retry_exhaustion_safety.cpp. */
					if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) {
						return;
					}
					break;
				}
				case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_P:
				{
					gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					unsigned int repeat = 0;

					/* B. Van Houdt, SIGMETRICS 2013: Random+
					 * "repeatedly selects another block as long as the selected
					 * block contains b valid pages (as it is useless to erase a
					 * full block)" -- i.e. retries on all-valid, not merely on
					 * not-yet-closed. The prior condition retried only on "not a
					 * write frontier or a block with free pages"
					 * (Current_page_write_index < pages_no_per_block) or unsafe;
					 * it accepted a closed, safe, ALL-VALID block immediately,
					 * stopping the search before it ever reached a genuinely
					 * reclaimable (invalid-page-bearing) candidate elsewhere in
					 * the same plane within this same bounded retry budget. This
					 * never let an all-valid block actually get erased -- the
					 * unconditional "No invalid page to erase" guard below this
					 * switch already refused that for every policy -- but it did
					 * waste the attempt: a real, reachable victim was missed
					 * solely because an all-valid block was drawn first. Adding
					 * Invalid_page_count == 0 to the retry condition is the
					 * complete fix: it is the same bounded, uniform-random,
					 * with-replacement retry loop RANDOM/RANDOM_PP already use,
					 * just taught Random+'s one additional exclusion. See
					 * tests/unit/test_random_p_victim_eligibility.cpp. */
					//A write frontier block, a block with free pages, or an all-valid block should not be selected for garbage collection
					while ((pbke->Blocks[gc_candidate_block_id].Current_page_write_index < pages_no_per_block
							|| pbke->Blocks[gc_candidate_block_id].Invalid_page_count == 0
							|| !isSafeGcWlCandidate(pbke, gc_candidate_block_id))
						&& repeat++ < block_no_per_plane) {
						gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					}
					// See RANDOM's identical re-check above.
					if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) {
						return;
					}
					break;
				}
				case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_PP:
				{
					gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					unsigned int repeat = 0;

					//The selected gc block should have a minimum number of invalid pages
					while ((pbke->Blocks[gc_candidate_block_id].Current_page_write_index < pages_no_per_block
						|| pbke->Blocks[gc_candidate_block_id].Invalid_page_count < random_pp_threshold
						|| !isSafeGcWlCandidate(pbke, gc_candidate_block_id))
						&& repeat++ < block_no_per_plane) {
						gc_candidate_block_id = random_generator.UniformUint(0, block_no_per_plane - 1);
					}
					// See RANDOM's identical re-check above.
					if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) {
						return;
					}
					break;
				}
				case SSD_Components::GC_Block_Selection_Policy_Type::FIFO:
				{
					/* Block_usage_history records block
					 * IDs at ALLOCATION time (PlaneBookKeepingType::getAFreeBlock),
					 * not at closure, and nothing ever purges or invalidates an
					 * entry except the pop below -- so the oldest entry can
					 * currently be an active write frontier, a block already
					 * mid-GC/WL, or (in principle) a PSLC-mode block, exactly
					 * the four conditions isSafeGcWlCandidate exists to catch,
					 * none of which the two downstream guards below (already
					 * erasing; no invalid page to erase) reliably overlap.
					 * Unlike RANDOM/RANDOM_P/RANDOM_PP, FIFO had no
					 * per-candidate safety check at all -- not bounded by a
					 * retry budget, unconditional on every call. Peek before
					 * pop, and refuse (leaving the queue completely untouched)
					 * on an unsafe head: a successful peek is a no-op (the
					 * entry is popped exactly as before), and an unsafe head
					 * is deferred, not discarded or reordered, to be retried
					 * unchanged on this function's own next re-entry. The
					 * empty-queue guard is required for the same reason this
					 * case's own pre-existing bounded-refusal idiom is used
					 * everywhere else in this function: Block_usage_history.front()
					 * on an empty queue is undefined behavior, and a currently-
					 * empty history is exactly the degenerate case of "no
					 * eligible candidate" this function's other policies
					 * already terminate on safely. See
					 * tests/unit/test_fifo_victim_admission_safety.cpp. */
					if (pbke->Block_usage_history.empty()) {
						return;
					}
					gc_candidate_block_id = pbke->Block_usage_history.front();
					if (!isSafeGcWlCandidate(pbke, gc_candidate_block_id)) {
						return;
					}
					pbke->Block_usage_history.pop();
					break;
				}
				default:
					break;
			}

			/* A5.7 Stage A -- RGA VICTIM-SELECTION CORRECTNESS FALLBACK.
			 *
			 * RGA draws a bounded RANDOM sample of `rga_set_size` safe candidates
			 * (log2(block_no_per_plane) of them) and ranks only within that sample --
			 * it never looks at the rest of the plane. Measured on the real occ50
			 * fixture: 632 of 2887 calls that reached this switch picked a
			 * non-viable candidate (fails the invalid-page check just below) while a
			 * genuinely eligible block sat elsewhere in the SAME plane, unsampled.
			 * The two gates above this switch (Gate 1 concurrency, Gate 2 N-61 F>K)
			 * already ran and passed before any of this, so correcting the pick here
			 * changes WHICH block gets admitted, never WHETHER admission is allowed.
			 *
			 * Deliberately scoped to RGA only: GREEDY already scans exhaustively and
			 * cannot suffer this failure; FIFO's correctness is a staleness question,
			 * not a sampling one; RANDOM/RANDOM_P/RANDOM_PP carry the same shape of
			 * risk (confirmed for RANDOM_P specifically, empirically worse than RGA on
			 * the same fixture) but are an explicitly separate follow-up, not this
			 * stage's change.
			 *
			 * Triggers only when RGA's own pick already fails the exact predicate the
			 * unconditional check below enforces -- not a fresh, independent test, so
			 * this can never disagree with what Gate 4 would have decided anyway.
			 * Performs NO random draw (`random_generator` is not touched here): this
			 * is "preserve the attempt, then look elsewhere deterministically", not
			 * "try again." If nothing in the whole plane qualifies, gc_candidate_block_id
			 * is left exactly as RGA chose it, and the unconditional check below
			 * refuses on it exactly as it always has -- a genuine no-eligible-victim
			 * result, not a fabricated one.
			 *
			 * The scan below is GREEDY's own selection loop, copied rather than
			 * reused by calling into the GREEDY case or into
			 * FlashBlockManagerBase::GetColdestEligibleBlockId: that primitive ranks
			 * by MINIMUM ERASE COUNT (the wear-levelling question "which eligible
			 * block is least worn"), not by maximum invalid-page count (the GC
			 * question "which eligible block frees the most space") -- confirmed by
			 * reading GetColdestEligibleBlockId's own comparison. Routing this
			 * through it would have picked a DIFFERENT block than the one RGA itself
			 * is trying to approximate, silently changing the selection policy's
			 * character rather than correcting its sampling. GREEDY's loop asks
			 * exactly the right question, is already exercised and accepted in
			 * production, and this is a direct copy of it -- not a new, independently
			 * unreviewed algorithm. */
			if (block_selection_policy == SSD_Components::GC_Block_Selection_Policy_Type::RGA) {
				const BlockPoolSlotType& rga_pick = pbke->Blocks[gc_candidate_block_id];
				const bool rga_pick_is_eligible =
					rga_pick.Current_page_write_index == pages_no_per_block
					&& rga_pick.Invalid_page_count > 0
					&& pbke->Ongoing_erase_operations.find(gc_candidate_block_id) == pbke->Ongoing_erase_operations.end();
				if (!rga_pick_is_eligible) {
					bool fallback_found = false;
					flash_block_ID_type fallback_block_id = 0;
					for (flash_block_ID_type block_id = 0; block_id < block_no_per_plane; block_id++) {
						if (pbke->Blocks[block_id].Current_page_write_index == pages_no_per_block
							&& pbke->Blocks[block_id].Invalid_page_count > 0
							&& pbke->Ongoing_erase_operations.find(block_id) == pbke->Ongoing_erase_operations.end()
							&& isSafeGcWlCandidate(pbke, block_id)) {
							if (!fallback_found
								|| pbke->Blocks[block_id].Invalid_page_count > pbke->Blocks[fallback_block_id].Invalid_page_count) {
								fallback_block_id = block_id;
								fallback_found = true;
							}
						}
					}
					if (fallback_found) {
						gc_candidate_block_id = fallback_block_id;
					}
				}
			}

			//This should never happen, but we check it here for safty
			if (pbke->Ongoing_erase_operations.find(gc_candidate_block_id) != pbke->Ongoing_erase_operations.end()) {
				return;
			}

			NVM::FlashMemory::PhysicalPageAddress gc_candidate_address(plane_address);
			gc_candidate_address.BlockID = gc_candidate_block_id;
			BlockPoolSlotType* block = &pbke->Blocks[gc_candidate_block_id];

			//No invalid page to erase
			if (block->Current_page_write_index == 0 || block->Invalid_page_count == 0) {
				return;
			}

			//Run the state machine to protect against race condition
			block_manager->GCWLStarted(gc_candidate_address);
			pbke->Ongoing_erase_operations.insert(gc_candidate_block_id);

			//If there are ongoing requests targeting the candidate block, the gc execution should be postponed
			if (block_manager->CanExecuteGcWl(gc_candidate_address)) {
				/* THE BARRIER IS TAKEN ONLY WHEN THE GC ACTUALLY EXECUTES -- here, or in
				 * GCAndWLUnitBase::handleTransactionServicedSignalFromPHY once the block's
				 * in-flight user programs have finished. It used to be taken before this check.
				 *
				 * Taking it early is wrong because the barrier reads every valid page's LPA from
				 * the flash metadata, and a page is valid from the moment it is ALLOCATED while
				 * its LPA only reaches the chip when the program command executes. A block picked
				 * with programs still queued therefore locked pages whose LPA was not yet written,
				 * which is where the invalid LPA came from.
				 *
				 * Ported from commit baad989917a0. */
				address_mapping_unit->SetBarrierForAccessingPhysicalBlock(gc_candidate_address);
				device_stats_.Total_gc_executions++;
				tsu->PrepareForTransactionSubmit();

				NVMTransactionFlashER* gc_erase_tr = new NVMTransactionFlashER(Transaction_Source_Type::GC_WL, pbke->Blocks[gc_candidate_block_id].Stream_id, gc_candidate_address);
				//If there are some valid pages in block, then prepare flash transactions for page movement
				if (block->Current_page_write_index - block->Invalid_page_count > 0) {
					// NVMTransactionFlashWR's own fdpPlacementIdentifier parameter is
					// taken by value (copied at the call site below), and fdpInfo is
					// never used past this scope -- a local, automatic-storage value
					// is sufficient, with nothing to free afterward. This runs once
					// per GC execution that moves pages, so a heap allocation here
					// (as before) leaked for the entire remaining simulation.
					FDPPlacementIdentifierType fdpInfo(block->reclaimGroupId, block->reclaimUnitId);
					NVMTransactionFlashRD* gc_read = nullptr;
					NVMTransactionFlashWR* gc_write = nullptr;
					for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
						if (block_manager->IsPageValid(block, pageID)) {
							/* Attributed to the reclaim unit handle of the block being cleaned,
							 * i.e. the one the page is copied OUT of, not the frontier it lands
							 * on. The question the statistic answers is whose blocks GC has to
							 * clean survivors out of. */
							device_stats_.RecordGcPageCopy(block->reclaimUnitId);
							gc_candidate_address.PageID = pageID;

							if (use_copyback) {
								gc_write = new NVMTransactionFlashWR(
									Transaction_Source_Type::GC_WL,
									block->Stream_id,
									sector_no_per_page * SECTOR_SIZE_IN_BYTE,
									NO_LPA,
									address_mapping_unit->addressToPpa(gc_candidate_address),
									nullptr,
									fdpInfo,
									0,
									nullptr,
									0,
									INVALID_TIME_STAMP);
								gc_write->ExecutionMode = WriteExecutionModeType::COPYBACK;
								tsu->SubmitTransaction(gc_write);
							} else {
								gc_read = new NVMTransactionFlashRD(Transaction_Source_Type::GC_WL, block->Stream_id, sector_no_per_page * SECTOR_SIZE_IN_BYTE,
									NO_LPA, address_mapping_unit->addressToPpa(gc_candidate_address), gc_candidate_address, nullptr, 0, nullptr, 0, INVALID_TIME_STAMP);
								gc_write = new NVMTransactionFlashWR(
									Transaction_Source_Type::GC_WL,
									block->Stream_id,
									sector_no_per_page * SECTOR_SIZE_IN_BYTE,
									NO_LPA,
									NO_PPA,
									gc_candidate_address,
									nullptr,
									fdpInfo,
									0,
									gc_read,
									0,
									INVALID_TIME_STAMP);
								gc_write->ExecutionMode = WriteExecutionModeType::SIMPLE;
								gc_write->RelatedErase = gc_erase_tr;
								gc_read->RelatedWrite = gc_write;
								tsu->SubmitTransaction(gc_read);//Only the read transaction would be submitted. The Write transaction is submitted when the read transaction is finished and the LPA of the target page is determined
							}
							gc_erase_tr->Page_movement_activities.push_back(gc_write);
						}
					}
				}
				block->Erase_transaction = gc_erase_tr;
				if (gc_erase_tr->Page_movement_activities.size() == 0) {
					tsu->SubmitTransaction(gc_erase_tr);
				}

				tsu->Schedule();
			}
		}
	}

}
