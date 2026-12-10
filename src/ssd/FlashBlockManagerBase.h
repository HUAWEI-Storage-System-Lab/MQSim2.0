#ifndef BLOCKPOOLMANAGERBASE_H
#define BLOCKPOOLMANAGERBASE_H

#include <functional>
#include <list>
#include <cstdint>
#include <map>
#include <queue>
#include <set>
#include <vector>
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "GCAndWLUnitBase.h"
#include "Stats.h"
#include "PslcCapacityModel.h"
#include "../nvm_chip/FlashMemory/FlashTypes.h"

namespace SSD_Components
{
#define All_VALID_PAGE 0x0000000000000000ULL
	class GCAndWLUnitBase;
	/*
	* Block_Service_Status is used to impelement a state machine for each physical block in order to
	* eliminate race conditions between GC page movements and normal user I/O requests.
	* Allowed transitions:
	* 1: IDLE -> GC, IDLE -> USER
	* 2: GC -> IDLE, GC -> GC_UWAIT
	* 3: USER -> IDLE, USER -> GC_USER
	* 4: GC_UWAIT -> GC, GC_UWAIT -> GC_UWAIT
	* 5: GC_USER -> GC
	*/
	enum class Block_Service_Status {IDLE, GC_WL, USER, GC_USER, GC_UWAIT, GC_USER_UWAIT};
	enum class BlockAllocationSchemeType { MultiStream, FDP, ZNS };
	
	// Words of invalid-page bitmap one block of `pages_per_block` pages needs, at
	// one bit per page.  The extent of a block's bitmap is a property of its own
	// device's geometry, so it is derived here once and passed to the slot rather
	// than computed independently by each block manager.
	inline unsigned int PageVectorSizeFor(unsigned int pages_per_block)
	{
		const unsigned int bits_per_word = sizeof(uint64_t) * 8;
		return pages_per_block / bits_per_word + (pages_per_block % bits_per_word == 0 ? 0 : 1);
	}

	class BlockPoolSlotType
	{
	public:
		flash_block_ID_type BlockID;
		flash_page_ID_type Current_page_write_index;
		Block_Service_Status Current_status;
		// M2.2 Checkpoint 1.  Fixed at erase time (see FlashTypes.h's
		// BlockDensityMode comment); always NATIVE until a later checkpoint's
		// pSLC write-frontier actually allocates a block in PSLC mode. No
		// existing code path sets this to PSLC yet, so every block built
		// before this checkpoint's own tests is, and remains, NATIVE.
		BlockDensityMode Mode = BlockDensityMode::NATIVE;
		unsigned int Invalid_page_count;
		unsigned int Erase_count;
		// A bit sequence that keeps track of valid/invalid status of pages in the
		// block. A "0" means valid, and a "1" means invalid.
		//
		// The container carries its own extent, so the length this was allocated
		// with and the length it is later walked with are the same number and
		// cannot drift apart.  It used to be a raw `uint64_t*` whose length lived
		// in `static unsigned int Page_vector_size`: process-wide storage for a
		// per-device quantity, assigned by every block manager's constructor from
		// its own pages-per-block and read again as the loop bound in Erase().
		// With two devices of different geometry alive at once, one device erased
		// its blocks with the other's bound - under-clearing the invalid bits of a
		// larger device, or writing past the end of a smaller device's allocation.
		std::vector<uint64_t> Invalid_page_bitmap;
		stream_id_type Stream_id = NO_STREAM;
		bool Holds_mapping_data = false;
		bool Has_ongoing_gc_wl = false;
		NVMTransactionFlashER* Erase_transaction;
		bool Hot_block = false;//Used for hot/cold separation mentioned in the "On the necessity of hot and cold data identification to reduce the write amplification in flash-based SSDs", Perf. Eval., 2014.
		int Ongoing_user_read_count;
		int Ongoing_user_program_count;
		uint16_t reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
		uint16_t reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
		/* M2.5 Checkpoint 4 (Stage 3).  Set when this block is selected as a
		 * fold-back victim (the native destination block count its migration
		 * reserved), read and cleared at its erase completion to release that
		 * same reservation from PlaneBookKeepingType::FoldbackBlocksReserved.
		 * Carried on the block rather than looked up some other way because the
		 * erase-completion handler already has the block in hand and nothing
		 * else needs this value for the episode's duration. */
		unsigned int FoldbackReservedBlocks = 0;
		void Erase();
	};

	class PlaneBookKeepingType
	{
	public:
		// Length of Data_wf, GC_wf and Translation_wf.  Every block manager that
		// allocates those arrays must set this to the length it allocated; a plane
		// whose frontiers are absent leaves it zero.  Initialised here because it
		// used to be read before any manager assigned it.
		unsigned int AllocationGroupCount = 0;
		unsigned int Total_pages_count;
		unsigned int Free_pages_count;
		unsigned int Valid_pages_count;
		unsigned int Invalid_pages_count;
		// Running total of Blocks[].Invalid_page_count over this plane, moved in
		// lockstep with Invalid_pages_count so the two can be compared in O(1).
		// It exists to catch a page invalidated in the plane's aggregate but not
		// in the owning block's bitmap and counter, which is how Q-07 stayed
		// hidden: one-shot sealing booked its abandoned pages only in the plane,
		// so the block went on reporting them valid and the plane's count drifted
		// further at every erase.  checkBookkeepingCorrectness runs on every page
		// allocation, so this has to be a counter -- summing the blocks there
		// would make each allocation O(blocks per plane).
		unsigned int Invalid_pages_count_in_blocks = 0;
		unsigned int InvalidatedPagesOneShotProgramming;
		BlockPoolSlotType* Blocks;
		std::multimap<unsigned int, BlockPoolSlotType*> Free_block_pool;
		BlockPoolSlotType** Data_wf, ** GC_wf; //The write frontier blocks for data and GC pages. MQSim adopts Double Write Frontier approach for user and GC writes which is shown very advantages in: B. Van Houdt, "On the necessity of hot and cold data identification to reduce the write amplification in flash - based SSDs", Perf. Eval., 2014
		BlockPoolSlotType** Translation_wf; //The write frontier blocks for translation GC pages
		/* M2.4 Checkpoint 3 (Stage A).  A SEPARATE free pool and write-frontier
		 * array, disjoint from the native ones above by construction: a block is
		 * placed in exactly one of Free_block_pool / PSLC_Free_block_pool at
		 * initialization (M2.1 D1/D3), moving between them only on the sanctioned
		 * mode-transition path, which this checkpoint's own scope does not
		 * exercise (no fold-back, no reclamation). Native GC, native free-block
		 * credit (N-61) and every existing frontier/accounting function above
		 * read ONLY Free_block_pool/Data_wf/GC_wf/Translation_wf and are
		 * therefore structurally unaware these fields exist -- the isolation
		 * Stage A/D require is enforced by never routing a PSLC block through
		 * the native fields, not by a runtime check. Null/empty whenever pSLC is
		 * disabled or this plane's manager never populates it (FDP, ZNS). */
		std::multimap<unsigned int, BlockPoolSlotType*> PSLC_Free_block_pool;
		BlockPoolSlotType** PSLC_Data_wf = nullptr;
		/* M2.5 Checkpoint 4 (Stage 7/9).  The pSLC pool's own valid-page count,
		 * tracked separately from Valid_pages_count (which is device-wide and
		 * not mode-aware -- see the Checkpoint 2 report's documented boundary):
		 * this is the precise, page-granular basis for occupancy-percent
		 * admission/hysteresis decisions. Incremented on every pSLC program,
		 * decremented on every pSLC page invalidation (including one migrated
		 * by fold-back) -- see FlashBlockManagerBase::InvalidatePage. */
		unsigned int PSLC_Valid_pages_count = 0;
		/* M2.5 Checkpoint 4 (Stage 7).  Latched true at the high watermark,
		 * false again at the low watermark -- the hysteresis band itself.
		 * Consulted by PslcAdmissionOpen in addition to pool exhaustion. */
		bool PslcAdmissionClosedByHysteresis = false;
		/* M2.7 Checkpoint E liveness repair (forensically verified -- see
		 * docs/pslc/M2.7_FDP_PSLC_QUALIFICATION.md's event-driven-repair
		 * section). Set by GCAndWLUnitBase::CheckFoldbackRequired exactly
		 * when fold-back was genuinely required (the hysteresis/exhaustion
		 * gate above already passed) but the GREEDY scan found no victim
		 * SPECIFICALLY because at least one otherwise-eligible candidate
		 * (full, not a write frontier, not already mid-GC/WL) still had an
		 * outstanding program -- i.e., a later program completion on this
		 * plane, and only that, could make it eligible. Cleared the moment a
		 * victim is found (whether or not it then clears admission) or
		 * fold-back is no longer required. A write-issuance trigger will
		 * naturally reach this same state again on the next write, so this
		 * flag exists only to cover the case where no further write is ever
		 * issued on this plane -- see the completion-side consumer in
		 * handleTransactionServicedSignalFromPHY. Never set when the scan
		 * found nothing for an UNRELATED reason (every candidate is still a
		 * frontier, or none is full yet): no program completion would change
		 * that, so no recheck is requested for those cases, and the next
		 * recheck instead comes, as always, from the next write's own
		 * issuance-time trigger. */
		bool PslcFoldbackAwaitingProgramCompletion = false;
		/* M2.5 Checkpoint 4 (Stage 3).  Native destination blocks currently
		 * committed to in-flight fold-back episodes on this plane -- see
		 * GCAndWLUnitPageLevel::CheckFoldbackRequired and
		 * BlockPoolSlotType::FoldbackReservedBlocks. Bounded by the configured
		 * pSLC_Foldback_Reserve_Blocks_Per_Plane, independent of every other
		 * pool's own dynamic state (see the Stage 3 deadlock argument in
		 * docs/pslc/M2.5_CHECKPOINT4_REPORT.md). */
		unsigned int FoldbackBlocksReserved = 0;
		std::queue<flash_block_ID_type> Block_usage_history;//A fifo queue that keeps track of flash blocks based on their usage history
		std::set<flash_block_ID_type> Ongoing_erase_operations;
		BlockPoolSlotType* getAFreeBlock(bool for_mapping_data);
		unsigned int getFreeBlockPoolSize();
		void checkBookkeepingCorrectness(const NVM::FlashMemory::PhysicalPageAddress& plane_address);
		void addToFreeBlockPool(BlockPoolSlotType* block, bool consider_dynamic_wl);
		/* M2.4 Checkpoint 3 (Stage A/C).  Unlike getAFreeBlock, exhaustion of the
		 * pSLC pool is an ordinary, expected condition (the direct-bypass policy
		 * routes the next write to native instead), never a fatal resource error
		 * -- so this returns nullptr on an empty pool rather than PRINT_ERROR. */
		BlockPoolSlotType* getAFreePslcBlock();
		void addToPslcFreeBlockPool(BlockPoolSlotType* block);
	};

	class FlashBlockManagerBase
	{
		friend class AddressMappingUnitPageLevel;
		friend class GCAndWLUnitPageLevel;
		friend class GCAndWLUnitBase;
	public:
		FlashBlockManagerBase(
                GCAndWLUnitBase* gc_and_wl_unit,
                unsigned int max_allowed_block_erase_count,
                unsigned int channel_count,
                unsigned int chipsPerChannel,
                unsigned int die_no_per_chip,
                unsigned int plane_no_per_die,
                unsigned int block_no_per_plane,
                unsigned int page_no_per_block,
			    BlockAllocationSchemeType type,
                // M2.2 Checkpoint 1.  Stored as a MEMBER rather than read from
                // FlashParameterSet::Flash_Technology directly, specifically so
                // this header introduces no new link-time dependency on
                // FlashParameterSet.cpp -- every existing unit test that links
                // FlashBlockManagerBase/GCAndWLUnitBase (most of them) would
                // otherwise fail to build with an undefined-symbol error, since
                // none of their Makefile TU lists include it. Defaulted to QLC,
                // which is inert for every existing configuration: it is only
                // ever consulted for a block whose Mode is PSLC, and nothing
                // sets that before a later checkpoint's write-frontier exists.
                Flash_Technology_Type flash_technology = Flash_Technology_Type::QLC,
                // M2.4 Checkpoint 3 (Stage A).  Trailing defaults preserve every
                // existing construction call site unchanged: FDP and ZNS never
                // pass these, so PslcEnabled() is unconditionally false for them
                // regardless of the device's own pSLC_Enabled -- the structural
                // half of Stage E's "FDP/ZNS must not silently inherit unsupported
                // pSLC routing" (the other half is DeviceParameterSet's explicit
                // config-time rejection of pSLC+FDP and pSLC+ZNS).
                bool pslc_enabled = false,
                unsigned int pslc_reservation_percent = 0,
                // M2.5 Checkpoint 4 (Stage 7).  Forwarded unchanged from
                // DeviceParameterSet's existing, previously-dormant pSLC_Fold_*
                // fields (Checkpoint 1). Defaults reproduce "no hysteresis band"
                // (100/0) and "no reservation" (0), both inert unless pslc_enabled.
                unsigned int pslc_fold_high_watermark_percent = 100,
                unsigned int pslc_fold_low_watermark_percent = 0,
                unsigned int pslc_foldback_reserve_blocks_per_plane = 0,
                // M5 Phase 3A.  Forwarded from DeviceParameterSet::
                // pSLC_Max_Erase_Count, the same way every other pSLC scalar
                // above already is -- stored as a member rather than read from
                // the static directly, for the identical reason
                // flash_technology is: no new link-time dependency on
                // DeviceParameterSet.cpp for every existing unit test that
                // links this file without it. Default 0 is inert (every
                // pslc_enabled configuration validates this field positive
                // before construction; a disabled or unit-test-only manager
                // never reaches the comparison this guards).
                unsigned int pslc_max_erase_count = 0);
		virtual ~FlashBlockManagerBase();
		virtual void AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction) = 0;
		virtual void AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction) = 0;
		virtual void AllocateBlockPageForGcWrite(NVMTransactionFlashWR* flashWriteTransaction, const NVM::FlashMemory::PhysicalPageAddress& oldAddress) = 0;
		virtual void AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR* transaction, bool is_for_gc) = 0;
		virtual void AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type stream_id, const NVM::FlashMemory::PhysicalPageAddress& plane_address, std::vector<NVM::FlashMemory::PhysicalPageAddress>& page_addresses, const FDPPlacementIdentifierType& placement) = 0;
		virtual void SealOneShotWordline(const NVMTransactionFlashWR* transaction, unsigned int one_shot_bundle_size) = 0;

		/* M2.4 Checkpoint 3 (Stage B); M2.7 Checkpoint C.  NOT pure virtual:
		 * only FlashBlockManagerMultiStream and (as of Checkpoint C)
		 * FlashBlockManagerFDP override this meaningfully. The base body is
		 * reached only if a caller mis-dispatches to a manager that never
		 * populates a pSLC pool (ZNS, or FDP/MultiStream with pSLC disabled)
		 * -- structurally unreachable from AddressMappingUnitPageLevel's own
		 * routing decision, which never calls this unless PslcEnabled() is
		 * true -- so this is a defensive backstop, not a reachable
		 * production path. */
		virtual void AllocateBlockPagePslcUserWrite(NVMTransactionFlashWR* flashWriteTransaction);

		/* M2.7 Checkpoint C.  Polymorphic hooks letting AddressMappingUnitPageLevel's
		 * single, shared foreground-write call site stay manager-agnostic --
		 * no FDP-specific branch or cast is introduced there. Both default to
		 * exactly today's MultiStream/ZNS behavior, so neither changes
		 * anything for a manager that does not override them: an unmodified
		 * subclass is, by construction, byte-identical to before this
		 * checkpoint.
		 *
		 * ResolvePslcFrontierIndex: the index PslcAdmissionOpen and
		 * AllocateBlockPagePslcUserWrite should use into PSLC_Data_wf for this
		 * transaction. The base default reproduces the flat stream-id
		 * indexing MultiStream's own PSLC_Data_wf (sized to
		 * totalConcurrentStreamsNo_) already uses -- numerically identical to
		 * omitting PslcAdmissionOpen's pslc_frontier_index parameter entirely.
		 * FlashBlockManagerFDP overrides this to its own
		 * managementId(stream, rgi, ruh) formula, since its PSLC_Data_wf is
		 * sized to AllocationGroupCount (stream x RUH x RGI).
		 *
		 * PslcAllowsLazyFrontierAcquisition: whether a null PSLC_Data_wf slot
		 * should be read as "admission open, a frontier can be acquired from
		 * PSLC_Free_block_pool now" (true) or "permanently closed" (false).
		 * The base default is false, exactly matching MultiStream's own
		 * long-qualified semantics (its frontiers are allocated EAGERLY at
		 * construction, so a null slot there means "never had one" or
		 * "exhausted, permanently" -- both correctly stay closed). Changing
		 * this default would risk reopening a genuine, pre-existing,
		 * out-of-scope MultiStream behavior this checkpoint's own regression
		 * gate forbids touching ("byte-identical for every config without
		 * FDP+pSLC enabled") -- so it is FlashBlockManagerFDP alone that
		 * overrides this to true, matching D2's lazy, per-RUH acquisition
		 * model, where a null slot legitimately means "not yet acquired",
		 * not "permanently closed". */
		virtual int ResolvePslcFrontierIndex(const NVMTransactionFlashWR* transaction) const
		{
			return (int)transaction->Stream_id;
		}
		virtual bool PslcAllowsLazyFrontierAcquisition() const { return false; }

		inline bool PslcEnabled() const { return pslc_enabled_; }
		inline unsigned int GetPslcReservedBlocksPerPlane() const { return pslc_reserved_blocks_per_plane_; }

		/* M2.4 Checkpoint 3 (Stage B/C).  A pure query -- never allocates,
		 * never mutates -- answering whether AllocateBlockPagePslcUserWrite can
		 * place one more page for this plane+stream right now: either the
		 * current pSLC frontier has room, or a replacement block is waiting in
		 * PSLC_Free_block_pool. False whenever pSLC is disabled, this plane
		 * never had a pSLC frontier for this stream (more concurrent streams
		 * than reserved blocks -- see the initialization note in
		 * FlashBlockManagerMultiStream.cpp), or admission has permanently
		 * closed after exhaustion (Stage C: no fold-back exists in this
		 * checkpoint to reopen it). The direct-bypass policy is simply "call
		 * this first; if false, use the unchanged native allocator instead" --
		 * there is no separate admission state machine to keep in sync.
		 *
		 * M2.7 Checkpoint B.  Two trailing, defaulted parameters, added without
		 * touching the behavior above for any existing caller:
		 *
		 * `pslc_frontier_index`: when >= 0, indexes PSLC_Data_wf by this value
		 * instead of the bare `stream_id`. FlashBlockManagerMultiStream's own
		 * call site (AddressMappingUnitPageLevel.cpp) never passes it, so its
		 * indexing is unchanged. FlashBlockManagerFDP needs a richer index --
		 * its PSLC_Data_wf is sized to AllocationGroupCount (stream x RUH x
		 * RGI), not to the stream count alone -- and Checkpoint C's own
		 * caller computes that index via FlashBlockManagerFDP's existing
		 * managementId(stream, rgi, ruh) formula, the SAME formula its native
		 * Data_wf/Translation_wf/GC_wf frontiers already use.
		 *
		 * `allow_frontier_acquisition`: MultiStream's existing design gives
		 * every stream its pSLC frontier EAGERLY at construction (see
		 * FlashBlockManagerMultiStream.cpp's own initialization comment), so a
		 * null frontier there means "this stream never had one" or "exhausted,
		 * permanently closed" -- `false` is correct for both, and every
		 * existing call site relies on that by never passing this parameter.
		 * D2 forbids FDP from eagerly giving every one of its (far more
		 * numerous) RUHs a frontier up front, so FDP's frontiers start, and
		 * stay, null until first use -- for FDP, a null frontier with blocks
		 * actually sitting in the shared PSLC_Free_block_pool must read as
		 * "admission open, a frontier can be acquired now", not "permanently
		 * closed". Checkpoint C's own caller passes `true` here; nothing in
		 * this checkpoint ever does, so this is pure, inert preparation: with
		 * PSLC_Data_wf never populated for FDP yet (no carve-out exists until
		 * Checkpoint C), PSLC_Free_block_pool stays empty and this still
		 * returns false for every FDP RUH, exactly as the architecture
		 * document's own Checkpoint B test requirement describes. */
		inline bool PslcAdmissionOpen(const NVM::FlashMemory::PhysicalPageAddress& plane_address, stream_id_type stream_id,
			int pslc_frontier_index = -1, bool allow_frontier_acquisition = false)
		{
			if (!pslc_enabled_) {
				return false;
			}
			PlaneBookKeepingType* plane_record = GetPlaneBookkeepingEntry(plane_address);
			// M2.5 Checkpoint 4 (Stage 7).  The high/low-watermark hysteresis band
			// is an ADDITIONAL, earlier closing condition on top of true pool
			// exhaustion below: admission can close well before the last pSLC
			// page is actually consumed, leaving the band for fold-back to drain
			// in the background. Checked first since it is cheaper (one bool)
			// than the frontier/pool inspection that follows.
			if (plane_record->PslcAdmissionClosedByHysteresis) {
				return false;
			}
			const unsigned int idx = (pslc_frontier_index >= 0) ? (unsigned int)pslc_frontier_index : (unsigned int)stream_id;
			if (plane_record->PSLC_Data_wf == nullptr) {
				return false;
			}
			if (plane_record->PSLC_Data_wf[idx] == nullptr) {
				if (allow_frontier_acquisition) {
					return plane_record->PSLC_Free_block_pool.size() > 0;
				}
				return false;
			}
			const unsigned int bits = PslcCapacity::BitsPerCell(flash_technology_);
			const unsigned int effective_cap = pagesPerBlock / bits;
			if (plane_record->PSLC_Data_wf[idx]->Current_page_write_index < effective_cap) {
				return true;
			}
			return plane_record->PSLC_Free_block_pool.size() > 0;
		}

		/* M2.5 Checkpoint 4 (Stage 7/9).  Percent of the plane's pSLC EFFECTIVE
		 * capacity (reservedBlocksPerPlane blocks, each worth pagesPerBlock/bits
		 * logical pages) currently holding valid data. Pure integer arithmetic,
		 * rounded down, matching this project's existing convention for percent-
		 * of-capacity quantities (e.g. ReservedBlocksPerPlane's own callers).
		 * Zero whenever pSLC is disabled or no blocks were reserved. */
		inline unsigned int PslcOccupancyPercent(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
		{
			if (!pslc_enabled_ || pslc_reserved_blocks_per_plane_ == 0) {
				return 0;
			}
			PlaneBookKeepingType* plane_record = GetPlaneBookkeepingEntry(plane_address);
			const unsigned int bits = PslcCapacity::BitsPerCell(flash_technology_);
			const unsigned int effective_cap = pagesPerBlock / bits;
			const uint64_t total_effective_pages = (uint64_t)pslc_reserved_blocks_per_plane_ * (uint64_t)effective_cap;
			if (total_effective_pages == 0) {
				return 0;
			}
			return (unsigned int)((100ULL * (uint64_t)plane_record->PSLC_Valid_pages_count) / total_effective_pages);
		}

		inline unsigned int GetPslcFoldHighWatermarkPercent() const { return pslc_fold_high_watermark_percent_; }
		inline unsigned int GetPslcFoldLowWatermarkPercent() const { return pslc_fold_low_watermark_percent_; }
		inline unsigned int GetPslcFoldbackReserveBlocksPerPlane() const { return pslc_foldback_reserve_blocks_per_plane_; }
		inline unsigned int GetPslcMaxEraseCount() const { return pslc_max_erase_count_; }

		/* N-61.  True when servicing this synthetic read for an unmapped LPA would have
		 * to roll the data write frontier into a new block taken from Free_block_pool.
		 * A pure query: it changes nothing, so a caller that does not like the answer
		 * can walk away with no state to unwind.  False here because the base has no
		 * frontier of its own -- `FlashBlockManagerZNS` computes the address from the
		 * LPA and never takes a free block for one of these reads. */
		virtual bool NonexistingUserReadWouldConsumeFreeBlock(NVMTransactionFlashRD* readTransaction)
		{
			(void)readTransaction;
			return false;
		}
		inline void InvalidatePage(NVM::FlashMemory::PhysicalPageAddress& page_address)
        {
            PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
            plane_record->Invalid_pages_count++;
            plane_record->Valid_pages_count--;
            plane_record->Blocks[page_address.BlockID].Invalid_page_count++;
            plane_record->Invalid_pages_count_in_blocks++;
            plane_record->Blocks[page_address.BlockID].Invalid_page_bitmap[page_address.PageID / 64] |= ((uint64_t)0x1) << (page_address.PageID % 64);
            // M2.5 Checkpoint 4 (Stage 7).  The pSLC occupancy counter is kept in
            // lockstep with this call -- the SAME primitive both an ordinary
            // host overwrite and a fold-back migration's post-copy invalidation
            // use -- so occupancy always reflects reality the instant either one
            // runs, with no separate bookkeeping path to drift out of sync.
            if (plane_record->Blocks[page_address.BlockID].Mode == BlockDensityMode::PSLC
                && plane_record->PSLC_Valid_pages_count > 0) {
                plane_record->PSLC_Valid_pages_count--;
            }
        }
        /* A page invalidated while the initial device state is being built goes
         * FREE -> INVALID.  It was never valid, so the valid count must not move --
         * and the two callers already counted the invalidation, so this must not
         * count it a second time.  It used to do both: `Invalid_pages_count++`
         * alongside the caller's own increment, and `Valid_pages_count--` for a page
         * that had never been counted valid.  Every invalidated page therefore
         * inflated the plane's invalid count by one and deflated its valid count by
         * one, which is what garbage-collection victim selection reads.  Caught by
         * the Stage 6B.3 preconditioning audit: a plane reported fewer valid
         * physical pages than the mapping table had entries for.
         *
         * This function now owns the whole accounting for the transition and the
         * callers own none of it. */
        inline void InvalidatePageInPreconditioning(NVM::FlashMemory::PhysicalPageAddress& page_address)
        {
            PlaneBookKeepingType* plane_record = &plane_manager[page_address.ChannelID][page_address.ChipID][page_address.DieID][page_address.PlaneID];
            plane_record->Invalid_pages_count++;
            plane_record->Free_pages_count--;
            plane_record->Blocks[page_address.BlockID].Invalid_page_count++;
            plane_record->Invalid_pages_count_in_blocks++;
            plane_record->Blocks[page_address.BlockID].Invalid_page_bitmap[page_address.PageID / 64] |= ((uint64_t)0x1) << (page_address.PageID % 64);
        }
        /* Sealing a one-shot wordline that never filled up abandons every page from
         * the block's write index to the next wordline boundary: the wordline cannot
         * be programmed again, so those pages will never hold data.  They make the
         * same FREE -> INVALID transition a page invalidated during preconditioning
         * makes, so the same function owns all of it -- plane counts, the block's
         * counter, and the block's validity bitmap -- and the caller books none of
         * it itself.
         *
         * Sealing used to adjust only Free_pages_count and Invalid_pages_count on the
         * plane and leave the block untouched.  The abandoned pages therefore stayed
         * VALID below Current_page_write_index while never being programmed, so their
         * flash metadata kept NO_LPA.  Garbage collection reached one of them once the
         * block had no program outstanding and indexed the global mapping table with
         * NO_LPA, which is Q-07; and because AddErasedBlockToPool returns only
         * block->Invalid_page_count to the plane, erasing such a block leaked every
         * abandoned page out of the free count for good.
         *
         * InvalidatedPagesOneShotProgramming is counted here rather than by the
         * invalidation primitive because it is specific to one-shot sealing. */
        inline void InvalidateOneShotAbandonedPages(const NVM::FlashMemory::PhysicalPageAddress& plane_address,
            const flash_block_ID_type block_id, const unsigned int first_page, const unsigned int end_page)
        {
            NVM::FlashMemory::PhysicalPageAddress page_address(plane_address);
            page_address.BlockID = block_id;
            for (unsigned int page_id = first_page; page_id < end_page; page_id++) {
                page_address.PageID = page_id;
                InvalidatePageInPreconditioning(page_address);
            }
            plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID]
                .InvalidatedPagesOneShotProgramming += end_page - first_page;
        }
		void AddErasedBlockToPool(const NVM::FlashMemory::PhysicalPageAddress& address);
		/* M5 Phase 3A (pSLC endurance enforcement).  Device-wide count of pSLC
		 * blocks AddErasedBlockToPool has permanently withheld from
		 * PSLC_Free_block_pool because their Erase_count reached the
		 * configured pSLC_Max_Erase_Count. Read by FTL::ReportResultsInXML;
		 * never reset, never decremented. */
		unsigned long GetPslcBlocksRetired() const { return pslc_blocks_retired_; }
		// Valid pages currently held in a plane, user data and mapping pages alike.
		// Used to audit the state preconditioning constructed against the mapping
		// table that is supposed to describe it.
		inline unsigned int GetValidPagesCount(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const
		{
			return plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].Valid_pages_count;
		}
		inline unsigned int GetPoolSize(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
		{
			return (unsigned int)plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].Free_block_pool.size();
		}

		/* Stage B2 physical-quiescence barrier.  True iff any plane has an
		 * admitted-but-unfinished GC/WL episode (Ongoing_erase_operations
		 * nonempty -- toggled in lockstep with every affected block's own
		 * Has_ongoing_gc_wl flag, so checking the plane-level set alone is
		 * equivalent to also checking every block) or an outstanding pSLC
		 * fold-back reservation/awaiting-completion state. Read-only; does
		 * not admit, deny, or otherwise influence any GC/fold-back decision. */
		inline bool HasOutstandingGcOrFoldbackWork() const
		{
			for (unsigned int ch = 0; ch < channelCount; ch++) {
				for (unsigned int c = 0; c < chipsPerChannel; c++) {
					for (unsigned int d = 0; d < diesPerChip; d++) {
						for (unsigned int p = 0; p < planesPerDie; p++) {
							const PlaneBookKeepingType& plane = plane_manager[ch][c][d][p];
							if (!plane.Ongoing_erase_operations.empty() ||
								plane.FoldbackBlocksReserved != 0 ||
								plane.PslcFoldbackAwaitingProgramCompletion) {
								return true;
							}
						}
					}
				}
			}
			return false;
		}

		struct DeviceOccupancySummary
		{
			uint64_t total_valid_pages = 0;
			uint64_t total_invalid_pages = 0;
			uint64_t total_free_blocks = 0;
		};
		/* Stage B2 phase-boundary snapshot reporting.  A plain read-only sum
		 * of each plane's own already-tracked Valid_pages_count/
		 * Invalid_pages_count/Free_block_pool.size() -- no new bookkeeping,
		 * no change to how any of the three is maintained. */
		inline DeviceOccupancySummary GetDeviceOccupancySummary() const
		{
			DeviceOccupancySummary summary;
			for (unsigned int ch = 0; ch < channelCount; ch++) {
				for (unsigned int c = 0; c < chipsPerChannel; c++) {
					for (unsigned int d = 0; d < diesPerChip; d++) {
						for (unsigned int p = 0; p < planesPerDie; p++) {
							const PlaneBookKeepingType& plane = plane_manager[ch][c][d][p];
							summary.total_valid_pages += plane.Valid_pages_count;
							summary.total_invalid_pages += plane.Invalid_pages_count;
							summary.total_free_blocks += plane.Free_block_pool.size();
						}
					}
				}
			}
			return summary;
		}

		/* N-61.  The free-block credit rule, for a consumer that is NOT garbage
		 * collection.  With F free blocks and K admitted GC episodes, the exact
		 * remaining GC destination-block demand D satisfies D <= K, so a non-GC
		 * allocation is safe exactly when F > K: afterwards F' = F - 1 >= K >= D, and
		 * every admitted episode can still finish.
		 *
		 * K is `Ongoing_erase_operations` -- a victim enters it at admission and leaves
		 * only when its erase completes -- so no new state is needed.
		 *
		 * This is NOT `GCAndWLUnitBase::StopServicingWrites`.  That predicate compares
		 * the pool against the CONFIGURED concurrency maximum rather than the episodes
		 * actually admitted, so it throttles whenever the pool is low even when no GC
		 * is running and every block is free to use.  Gating the synthetic-read path on
		 * it over-throttled reads and stalled the device; gating on the credit rule
		 * protects exactly the capacity that admitted GC work can still need. */
		inline bool NonGcAllocationHasFreeBlockCredit(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
		{
			const PlaneBookKeepingType& plane_record =
				plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];

			return plane_record.Free_block_pool.size() > plane_record.Ongoing_erase_operations.size();
		}
		flash_block_ID_type GetColdestBlockId(const NVM::FlashMemory::PhysicalPageAddress& plane_address);
		/* The same minimum-erase-count selection, restricted to the blocks the caller
		 * will accept.  Returns false, and leaves `coldest_block_id` alone, when the
		 * plane has no block the predicate admits.
		 *
		 * This exists because "the coldest block of the plane" and "the coldest block a
		 * maintenance operation can actually take" are different questions, and static
		 * wear levelling was asking the first one.  `GetColdestBlockId` minimises over
		 * EVERY block of the plane, free-pool and write-frontier blocks included; while
		 * any block of the plane has never been erased, that block is the answer, and it
		 * is by definition a block with nothing to migrate.  Measured on the shipped
		 * gc_pressure fixture: 152 selections, 152 rejections, every one of them an
		 * unwritten write frontier, and zero wear-levelling executions.
		 *
		 * The unfiltered overload keeps its exact contract and its callers -- garbage
		 * collection's victim policy in GCAndWLUnitPageLevel::CheckGcRequired is one of
		 * them -- by delegating here with no predicate, so the plane is scanned by one
		 * implementation and the two cannot drift apart.  With no predicate the result,
		 * including the lowest-index tie-break, is the one the original loop produced.
		 *
		 * The predicate is evaluated BEFORE the minimum is taken, never after it: the
		 * point is to pass over an ineligible block and go on considering the rest, not
		 * to pick one and give up. */
		bool GetColdestEligibleBlockId(const NVM::FlashMemory::PhysicalPageAddress& plane_address,
			const std::function<bool(flash_block_ID_type)>& eligible,
			flash_block_ID_type& coldest_block_id);
		/* A block with no FREE page left: every page of it has been programmed, whether it
		 * is still valid or has since been invalidated.
		 *
		 * `pagesPerBlock` here is this manager's own block capacity -- the quantity the
		 * block's invalid-page bitmap is sized from and the quantity its Erase() clears --
		 * so the question is asked of the device the block belongs to.  The write index on
		 * its own does not answer it: a block in the middle of being filled also has a
		 * non-zero index.  Every frontier in the tree is retired at exactly this equality
		 * (FlashBlockManagerFDP 142/180/221/239/335/388/428/460,
		 * FlashBlockManagerMultiStream 125), one-shot sealing included -- which advances the
		 * index to the wordline boundary and books the pages it abandons as INVALID rather
		 * than leaving them free -- so a used non-frontier block satisfies it and a
		 * partially written one does not. */
		/* M2.2 Checkpoint 1.  A PSLC-mode block's effective (logical) page count
		 * is pagesPerBlock/bits_per_cell(Flash_Technology), not pagesPerBlock --
		 * see docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §2.3. With no block
		 * ever placed into PSLC mode yet (no allocation path does so before a
		 * later checkpoint), block->Mode is always NATIVE today, so this is
		 * byte-identical to the previous, unconditional comparison for every
		 * existing configuration -- the mode-dependent branch exists and is
		 * unit-tested, but is not yet reachable from any live code path. */
		inline bool IsBlockFullyWritten(const BlockPoolSlotType* block) const
		{
			if (block->Mode == BlockDensityMode::PSLC) {
				const unsigned int bits = PslcCapacity::BitsPerCell(flash_technology_);
				return block->Current_page_write_index == (pagesPerBlock / bits);
			}
			return block->Current_page_write_index == pagesPerBlock;
		}

		/* M2.3 Checkpoint 2.  The device's own Flash_Technology, exposed so a
		 * controlled test (or a future checkpoint's own allocator) can
		 * compute the correct physical-page stride for a block it is about
		 * to mark PSLC, via PslcCapacity::PhysicalPageIdForLogicalWrite,
		 * without needing a second, independent source of this value. */
		inline Flash_Technology_Type GetFlashTechnology() const { return flash_technology_; }

		/* M2.3 Checkpoint 2.  The ONLY sanctioned way to change a block's
		 * BlockDensityMode -- direct field mutation remains possible (the
		 * field is public, for the same reason BlockPoolSlotType's other
		 * fields are), but this is what enforces the approved rule: "a block
		 * must not change operating mode while it contains live data."
		 * Requires the block to be freshly erased (no write index advanced,
		 * no invalid pages outstanding) -- i.e. mode may only change across
		 * an erase cycle, never mid-residency. PRINT_ERRORs (loud, fatal,
		 * matching this codebase's own convention for a violated invariant
		 * rather than a silent no-op or a quiet clamp) if the block is not
		 * in that state. Idempotent: setting a block to the mode it already
		 * has is always legal, live data or not. */
		inline void SetBlockMode(BlockPoolSlotType* block, BlockDensityMode mode)
		{
			if (mode == block->Mode) {
				return;
			}
			if (block->Current_page_write_index != 0 || block->Invalid_page_count != 0) {
				PRINT_ERROR("FlashBlockManagerBase::SetBlockMode: cannot change a block's operating "
					"mode while it contains live data (Current_page_write_index="
					<< block->Current_page_write_index << ", Invalid_page_count=" << block->Invalid_page_count
					<< "). A block's mode may only change across an erase cycle, never mid-residency.")
			}
			block->Mode = mode;
		}

		unsigned int GetMinMaxEraseDifference(const NVM::FlashMemory::PhysicalPageAddress& plane_address);
		// P5: max(Erase_count) - min(Erase_count) over every physical block in the device.
		unsigned int GetGlobalEraseCountSpread() const noexcept;
		void SetGCAndWLUnit(GCAndWLUnitBase* );
		// Attach the owning device's erase histogram.  Not owned here: the FTL
		// holds it by value and outlives this manager, which SSDDevice's
		// destructor deletes before the FTL.  A manager with none attached - one
		// built standalone in a test, with no device behind it - records nothing.
		void SetEraseHistogram(BlockEraseHistogram* histogram) { erase_histogram_ = histogram; }
		bool HasEraseHistogram() const { return erase_histogram_ != nullptr; }
		// M2.3 Checkpoint 2 (Step 2/4).  Made inline (moved out of
		// FlashBlockManagerBase.cpp, which it was previously the only member
		// of this header's new mode-aware call sites would have pulled in):
		// TSUBase::EffectiveOneShotBundleSize now calls this to read a target
		// block's Mode, and TSUBase.cpp linking the rest of
		// FlashBlockManagerBase.cpp's own, much larger dependency closure
		// (GCAndWLUnitBase.cpp and everything it in turn needs) for the sake
		// of this one four-index array lookup would widen several otherwise
		// unrelated unit tests' link requirements for no reason -- the same
		// kind of unnecessary new dependency Checkpoint 1's closure round
		// already fixed once (see IsBlockFullyWritten's own technology
		// threading) rather than resolved by broadening Makefile TU lists.
		inline PlaneBookKeepingType* GetPlaneBookkeepingEntry(const NVM::FlashMemory::PhysicalPageAddress& plane_address)
		{
			return &(plane_manager[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID]);
		}
		bool BlockHasOngoingGcWl(const NVM::FlashMemory::PhysicalPageAddress& block_address);//Checks if there is an ongoing gc for block_address
		bool CanExecuteGcWl(const NVM::FlashMemory::PhysicalPageAddress& block_address);//Checks if the gc request can be executed on block_address (there shouldn't be any ongoing user read/program requests targeting block_address)
		void GCWLStarted(const NVM::FlashMemory::PhysicalPageAddress& block_address);//Updates the block bookkeeping record
		void GCWLFinished(const NVM::FlashMemory::PhysicalPageAddress& block_address);//Updates the block bookkeeping record
		void ReadTransactionServiced(const NVM::FlashMemory::PhysicalPageAddress& page_address);//Updates the block bookkeeping record
		void ProgramTransactionServiced(const NVM::FlashMemory::PhysicalPageAddress& page_address);//Updates the block bookkeeping record
		bool IsHavingOngoingProgram(const NVM::FlashMemory::PhysicalPageAddress& block_address);//Cheks if block has any ongoing program request
		bool IsPageValid(BlockPoolSlotType* block, flash_page_ID_type page_id);//Make the page invalid in the block bookkeeping record
		inline BlockAllocationSchemeType GetType()
		{
			return type_;
		}
		inline virtual FDPPlacementIdentifierType* DefaultFDPInfo()
		{
			return FDPPlacementIdentifierType::Null();
		}
		/* B2b no-hint FDP.  Called once, at the top of
		 * AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite, before any
		 * mapping mutation, existing-page invalidation, or native/pSLC frontier
		 * indexing -- for foreground (non-GC) writes only. Default no-op: a block
		 * manager with no RUH concept (MultiStream, ZNS) has nothing to resolve,
		 * so conventional and ZNS behavior is provably unchanged by construction,
		 * not by separate assertion. FlashBlockManagerFDP is the only override. */
		inline virtual void ResolveForegroundPlacementIdentifier(NVMTransactionFlashWR*) {}
	protected:
		// Borrowed, never owned; see SetEraseHistogram.  Null until the builder
		// attaches this manager to a device.
		BlockEraseHistogram* erase_histogram_{ nullptr };
		unsigned long pslc_blocks_retired_ = 0;
		BlockAllocationSchemeType type_;
		PlaneBookKeepingType ****plane_manager;//Keeps track of plane block usage information
		GCAndWLUnitBase *gc_and_wl_unit;
		unsigned int maxAllowedBlockEraseCount;
		unsigned int channelCount;
		unsigned int chipsPerChannel;
		unsigned int diesPerChip;
		unsigned int planesPerDie;
		unsigned int blocksPerPlane;
		unsigned int pagesPerBlock;
		// M2.2 Checkpoint 1.  See the constructor's trailing parameter comment.
		Flash_Technology_Type flash_technology_ = Flash_Technology_Type::QLC;
		// M2.4 Checkpoint 3 (Stage A).  See the constructor's trailing parameter
		// comment. pslc_reserved_blocks_per_plane_ is set once, by the derived
		// manager that actually populates a pSLC pool (FlashBlockManagerMultiStream),
		// during its own initialization -- never recomputed or resized afterward
		// ("do not dynamically resize pSLC pools").
		bool pslc_enabled_ = false;
		unsigned int pslc_reservation_percent_ = 0;
		unsigned int pslc_reserved_blocks_per_plane_ = 0;
		// M2.5 Checkpoint 4 (Stage 7).  See the constructor's trailing parameter comment.
		unsigned int pslc_fold_high_watermark_percent_ = 100;
		unsigned int pslc_fold_low_watermark_percent_ = 0;
		unsigned int pslc_foldback_reserve_blocks_per_plane_ = 0;
		unsigned int pslc_max_erase_count_ = 0;
		void readTransactionIssued(const NVM::FlashMemory::PhysicalPageAddress& page_address);//Updates the block bookkeeping record
		void programTransactionIssued(const NVM::FlashMemory::PhysicalPageAddress& page_address);//Updates the block bookkeeping record
	};
}

#endif//!BLOCKPOOLMANAGERBASE_H
