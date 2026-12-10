#include "FlashBlockManagerZNS.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashER.h"
#include "TSUBase.h"

namespace SSD_Components
{
	FlashBlockManagerZNS::FlashBlockManagerZNS(
		GCAndWLUnitBase* gc_and_wl_unit,
		unsigned int max_allowed_block_erase_count,
		unsigned int channel_count,
		unsigned int chipsPerChannel,
		unsigned int die_no_per_chip,
		unsigned int plane_no_per_die,
		unsigned int block_no_per_plane,
		unsigned int page_no_per_block,
		const ZNSConfig* zns_config,
		Flash_Technology_Type flash_technology)
		: FlashBlockManagerBase(gc_and_wl_unit, max_allowed_block_erase_count, channel_count,
			chipsPerChannel, die_no_per_chip, plane_no_per_die, block_no_per_plane,
			page_no_per_block, BlockAllocationSchemeType::ZNS, flash_technology),
		zns_config_(zns_config)
	{
		unsigned int total_zones = zns_config_->TotalZones();
		unsigned int stripe_planes = zns_config_->StripeChannels() * zns_config_->StripeChips() * 
									 zns_config_->StripeDies() * zns_config_->StripePlanes();
		unsigned int blocks_per_zone = zns_config_->BlocksPerZone();

		zone_block_map_.resize(total_zones);
		for (unsigned int i = 0; i < total_zones; ++i) {
			zone_block_map_[i].resize(stripe_planes);
			for (unsigned int j = 0; j < stripe_planes; ++j) {
				zone_block_map_[i][j].assign(blocks_per_zone, 0xFFFFFFFF); // 0xFFFFFFFF means unallocated
			}
		}

		initializeBookkeepingData();
	}

	FlashBlockManagerZNS::~FlashBlockManagerZNS()
	{
	}

	void FlashBlockManagerZNS::initializeBookkeepingData()
	{
		plane_manager = new PlaneBookKeepingType***[channelCount];
		for (unsigned int channelID = 0; channelID < channelCount; channelID++) {
			plane_manager[channelID] = new PlaneBookKeepingType**[chipsPerChannel];
			for (unsigned int chipID = 0; chipID < chipsPerChannel; chipID++) {
				plane_manager[channelID][chipID] = new PlaneBookKeepingType*[diesPerChip];
				for (unsigned int dieID = 0; dieID < diesPerChip; dieID++) {
					plane_manager[channelID][chipID][dieID] = new PlaneBookKeepingType[planesPerDie];

					for (unsigned int planeID = 0; planeID < planesPerDie; planeID++) {
						plane_manager[channelID][chipID][dieID][planeID].Total_pages_count = blocksPerPlane * pagesPerBlock;
						plane_manager[channelID][chipID][dieID][planeID].Free_pages_count = blocksPerPlane * pagesPerBlock;
						plane_manager[channelID][chipID][dieID][planeID].Valid_pages_count = 0;
						plane_manager[channelID][chipID][dieID][planeID].Invalid_pages_count = 0;
						plane_manager[channelID][chipID][dieID][planeID].Ongoing_erase_operations.clear();
						plane_manager[channelID][chipID][dieID][planeID].Blocks = new BlockPoolSlotType[blocksPerPlane];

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
							plane_manager[channelID][chipID][dieID][planeID].addToFreeBlockPool(&plane_manager[channelID][chipID][dieID][planeID].Blocks[blockID], false);
						}
						
						// In ZNS we don't have Write Frontiers per se, we just allocate blocks as needed.
						plane_manager[channelID][chipID][dieID][planeID].AllocationGroupCount = 0;
						plane_manager[channelID][chipID][dieID][planeID].Data_wf = nullptr;
						plane_manager[channelID][chipID][dieID][planeID].Translation_wf = nullptr;
						plane_manager[channelID][chipID][dieID][planeID].GC_wf = nullptr;
					}
				}
			}
		}
	}

	NVM::FlashMemory::PhysicalPageAddress FlashBlockManagerZNS::resolveZoneLocation(LPA_type lpa,
		unsigned int& zone_id, unsigned int& plane_index, unsigned int& block_index_in_zone) const
	{
		/* HARDENING (write-pointer / physical-addressing repair).
		 *
		 * Every bounds check below used to be advisory: the original code
		 * guarded only the final zone_block_map_ lookup, and guarded it with an
		 * `if` that, on failure, simply skipped assigning address.BlockID --
		 * leaving it at the default-constructed PhysicalPageAddress's BlockID,
		 * which is 0. A caller had no way to tell "this is block 0 because
		 * that's genuinely where the page lives" apart from "this is block 0
		 * because the bounds check silently gave up". Confirmed directly: an
		 * illegal write into a zone's unmapped padding tail (where
		 * block_index_in_zone, computed from the padding offset, exceeds this
		 * zone's configured block count) fell through exactly this guard and
		 * physically landed on block 0 of the SAME plane -- which happened to
		 * be a different, already-live zone's own legitimately-allocated block
		 * -- and was then physically programmed and completed there (see the
		 * write-pointer audit report).
		 *
		 * Every failure mode below now fails explicitly, before any physical
		 * allocation or bookkeeping mutation, and before returning any address
		 * at all -- including when this function is called directly (e.g. a
		 * unit test probing the mapping in isolation), independent of whether
		 * ZoneManager::AdmitAndCommitNativeUserWrite would also have rejected
		 * the same LPA earlier in the native-write path. */
		NVM::FlashMemory::PhysicalPageAddress address;
		unsigned int sector_no_per_page = zns_config_->ZoneCapacitySectors() / (zns_config_->BlocksPerZone() * zns_config_->StripeChannels() * zns_config_->StripeChips() * zns_config_->StripeDies() * zns_config_->StripePlanes() * pagesPerBlock);
		if (sector_no_per_page == 0) sector_no_per_page = 8; // fallback to 8 sectors (4KB) if math is off

		unsigned int zone_size_pages = zns_config_->ZoneSizeSectors() / sector_no_per_page;
		unsigned int zone_capacity_pages = zns_config_->ZoneCapacitySectors() / sector_no_per_page;
		zone_id = lpa / zone_size_pages;
		unsigned int page_offset_in_zone = lpa % zone_size_pages;

		if (zone_id >= zns_config_->TotalZones())
		{
			PRINT_ERROR("FlashBlockManagerZNS::resolveZoneLocation: LPA " << lpa << " resolves to zone "
				<< zone_id << ", but this namespace has only " << zns_config_->TotalZones()
				<< " zones. Refused before any physical allocation or bookkeeping mutation.")
		}
		if (page_offset_in_zone >= zone_capacity_pages)
		{
			PRINT_ERROR("FlashBlockManagerZNS::resolveZoneLocation: LPA " << lpa << " is at in-zone "
				<< "page offset " << page_offset_in_zone << " of zone " << zone_id << ", inside the "
				<< "unmapped [capacity, size) padding tail (zone capacity is " << zone_capacity_pages
				<< " pages). Refused before any physical allocation or bookkeeping mutation.")
		}

		unsigned int stripe_channels = zns_config_->StripeChannels();
		unsigned int stripe_chips = zns_config_->StripeChips();
		unsigned int stripe_dies = zns_config_->StripeDies();
		unsigned int stripe_planes = zns_config_->StripePlanes();

		unsigned int pages_per_stripe_step = stripe_channels * stripe_chips * stripe_dies * stripe_planes;

		unsigned int stripe_step_idx = page_offset_in_zone / pages_per_stripe_step;
		unsigned int plane_offset = page_offset_in_zone % pages_per_stripe_step;

		// Calculate hardware indices -- shared with ResetZone via decodePhysicalAddress
		// (P2-R3.4c), so the two can never independently drift on which physical
		// stripe group a zone belongs to.
		address = decodePhysicalAddress(zone_id, plane_offset);

		block_index_in_zone = stripe_step_idx / pagesPerBlock;
		address.PageID = stripe_step_idx % pagesPerBlock;

		// Map to block ID
		plane_index = plane_offset;

		if (zone_id >= zone_block_map_.size() || plane_index >= zone_block_map_[zone_id].size()
			|| block_index_in_zone >= zone_block_map_[zone_id][plane_index].size())
		{
			PRINT_ERROR("FlashBlockManagerZNS::resolveZoneLocation: LPA " << lpa << " resolves to zone "
				<< zone_id << ", plane index " << plane_index << ", block index " << block_index_in_zone
				<< " within the zone -- outside this zone's configured plane/block allocation ("
				<< (zone_id < zone_block_map_.size() ?
					(plane_index < zone_block_map_[zone_id].size() ?
						zone_block_map_[zone_id][plane_index].size() : 0) : 0)
				<< " block(s) per plane). Refused before any physical allocation or bookkeeping "
				<< "mutation; never mapped to a default block.")
		}

		return address;
	}

	bool FlashBlockManagerZNS::CanAdmitWrite(LPA_type lpa, NVM::FlashMemory::PhysicalPageAddress& out_plane_address)
	{
		unsigned int zone_id, plane_index, block_index_in_zone;
		out_plane_address = resolveZoneLocation(lpa, zone_id, plane_index, block_index_in_zone);

		flash_block_ID_type block_id = zone_block_map_[zone_id][plane_index][block_index_in_zone];
		if (block_id != 0xFFFFFFFF) {
			return true; // Already allocated -- the write lands on it directly, no fresh block needed.
		}
		PlaneBookKeepingType* pbke = GetPlaneBookkeepingEntry(out_plane_address);
		return !pbke->Free_block_pool.empty();
	}

	NVM::FlashMemory::PhysicalPageAddress FlashBlockManagerZNS::getAddressFromLPA(LPA_type lpa, unsigned int& block_index_in_zone,
		bool allow_dynamic_allocation)
	{
		unsigned int zone_id, plane_index;
		NVM::FlashMemory::PhysicalPageAddress address = resolveZoneLocation(lpa, zone_id, plane_index, block_index_in_zone);

		flash_block_ID_type block_id = zone_block_map_[zone_id][plane_index][block_index_in_zone];
		if (block_id == 0xFFFFFFFF) {
			if (!allow_dynamic_allocation) {
				PRINT_ERROR("FlashBlockManagerZNS::getAddressFromLPA: LPA " << lpa << " resolves to zone "
					<< zone_id << ", plane index " << plane_index << ", block index " << block_index_in_zone
					<< " within the zone -- no physical block has ever been allocated there (0xFFFFFFFF). "
					<< "A read must never allocate one; this LPA has not been written. Refused before "
					<< "any physical allocation or bookkeeping mutation.")
			}
			// Allocate dynamically
			PlaneBookKeepingType* pbke = &plane_manager[address.ChannelID][address.ChipID][address.DieID][address.PlaneID];
			if (!pbke->Free_block_pool.empty()) {
				auto it = pbke->Free_block_pool.begin();
				block_id = it->second->BlockID;
				pbke->Free_block_pool.erase(it);

				// Initialize block slot
				BlockPoolSlotType* block = &pbke->Blocks[block_id];
				block->Current_page_write_index = 0;
				// The block came off the free pool, so its counter is already zero
				// and this clears nothing; keep the plane's running block total in
				// step anyway, so the two can never drift apart here.
				pbke->Invalid_pages_count_in_blocks -= block->Invalid_page_count;
				block->Invalid_page_count = 0;
				for (uint64_t& word : block->Invalid_page_bitmap) {
					word = All_VALID_PAGE;
				}
				zone_block_map_[zone_id][plane_index][block_index_in_zone] = block_id;
			} else {
				PRINT_ERROR("No free blocks available for ZNS zone allocation.");
			}
		}
		address.BlockID = block_id;

		return address;
	}

	void FlashBlockManagerZNS::AllocateBlockPageForNonexistingUserRead(NVMTransactionFlashRD* readTransaction)
	{
		unsigned int block_index_in_zone = 0;
		readTransaction->address = getAddressFromLPA(readTransaction->LPA, block_index_in_zone, false);
	}

	void FlashBlockManagerZNS::AllocateBlockPageUserWrite(NVMTransactionFlashWR* flashWriteTransaction)
	{
		unsigned int block_index_in_zone = 0;
		flashWriteTransaction->address = getAddressFromLPA(flashWriteTransaction->LPA, block_index_in_zone);
		
		// Update bookkeeping
		PlaneBookKeepingType* pbke = &plane_manager[flashWriteTransaction->address.ChannelID]
												 [flashWriteTransaction->address.ChipID]
												 [flashWriteTransaction->address.DieID]
												 [flashWriteTransaction->address.PlaneID];
		pbke->Blocks[flashWriteTransaction->address.BlockID].Current_page_write_index++;
		pbke->Free_pages_count--;
		pbke->Valid_pages_count++;
		
		programTransactionIssued(flashWriteTransaction->address);
	}

	void FlashBlockManagerZNS::AllocateBlockPageForGcWrite(NVMTransactionFlashWR*, const NVM::FlashMemory::PhysicalPageAddress&)
	{
		PRINT_ERROR("GC write should not happen in ZNS");
	}

	void FlashBlockManagerZNS::AllocateBlockPageForAddrTranslationWrite(NVMTransactionFlashWR*, bool)
	{
		PRINT_ERROR("Address translation write should not happen in ZNS");
	}

	void FlashBlockManagerZNS::AllocatePagesAndInvalidateRemainingPreconditioning(const stream_id_type, const NVM::FlashMemory::PhysicalPageAddress&, std::vector<NVM::FlashMemory::PhysicalPageAddress>&, const FDPPlacementIdentifierType&)
	{
	}

	void FlashBlockManagerZNS::PreconditionPage(LPA_type lpa)
	{
		unsigned int block_index_in_zone = 0;
		NVM::FlashMemory::PhysicalPageAddress address = getAddressFromLPA(lpa, block_index_in_zone);

		PlaneBookKeepingType* pbke = &plane_manager[address.ChannelID][address.ChipID]
												   [address.DieID][address.PlaneID];
		pbke->Blocks[address.BlockID].Current_page_write_index++;
		pbke->Free_pages_count--;
		pbke->Valid_pages_count++;
	}

	void FlashBlockManagerZNS::SealOneShotWordline(const NVMTransactionFlashWR*, unsigned int)
	{
	}

	void FlashBlockManagerZNS::ResetZone(unsigned int zone_id)
	{
		if (zone_id >= zone_block_map_.size()) return;

		unsigned int stripe_planes = zns_config_->StripeChannels() * zns_config_->StripeChips() *
									 zns_config_->StripeDies() * zns_config_->StripePlanes();

		/* Deferred physical erase.  Logical reset completes here,
		 * synchronously, for every block the zone owns: each is detached from
		 * zone_block_map_ immediately, so none of them can be allocated to any
		 * zone (this one or another) before its physical erase actually
		 * completes -- a detached-but-not-yet-erased block sits in neither
		 * zone_block_map_ nor Free_block_pool, which is what "unavailable for
		 * allocation while awaiting physical erase" means here; no extra
		 * allocator-side gate is needed for that property. The physical erase
		 * itself is submitted through the existing flash scheduling/NAND
		 * timing infrastructure, same as any other erase transaction. A
		 * subsequent reset/refill cycle's own writes may proceed immediately
		 * using other, already-erased free blocks (getAddressFromLPA's
		 * ordinary dynamic allocation), independent of these erases completing.
		 *
		 * Reuses GCAndWLUnitBase::handleTransactionServicedSignalFromPHY's
		 * existing, source-independent ERASE completion handling for the
		 * actual pool-return/wear-accounting step (AddErasedBlockToPool is
		 * called there, exactly once per completed erase, the same way a
		 * conventional GC erase's completion is handled) -- no new completion
		 * handler is added here. Transaction_Source_Type::GC_WL is reused
		 * because it is the one category this codebase already uses for every
		 * physical erase (conventional GC's own four call sites all construct
		 * NVMTransactionFlashER with it); GCAndWLUnitZNS never runs
		 * conventional candidate-selection on its own blocks, so this does not
		 * risk entering any page-migration/conventional-mapping code path --
		 * these erases are bare (no Page_movement_activities), which is
		 * exactly the already-supported "no valid pages to migrate" case
		 * conventional GC itself uses when a victim is already fully invalid. */
		TSUBase* tsu = gc_and_wl_unit->GetTsu();
		tsu->PrepareForTransactionSubmit();

		for (unsigned int plane_index = 0; plane_index < stripe_planes; ++plane_index) {
			for (unsigned int b_idx = 0; b_idx < zone_block_map_[zone_id][plane_index].size(); ++b_idx) {
				flash_block_ID_type block_id = zone_block_map_[zone_id][plane_index][b_idx];
				if (block_id == 0xFFFFFFFF) continue;

				// Shared with getAddressFromLPA via decodePhysicalAddress
				// (P2-R3.4c), so a zone's blocks are always resolved against
				// the exact same physical group they were written into.
				NVM::FlashMemory::PhysicalPageAddress addr = decodePhysicalAddress(zone_id, plane_index);
				addr.BlockID = block_id;

				// Detach now, regardless of whether a physical erase is
				// actually required below -- logical reset does not wait for
				// anything physical.
				zone_block_map_[zone_id][plane_index][b_idx] = 0xFFFFFFFF;

				PlaneBookKeepingType* pbke = GetPlaneBookkeepingEntry(addr);
				BlockPoolSlotType* block = &pbke->Blocks[block_id];

				if (block->Current_page_write_index == 0) {
					// Nothing was ever written to this block (e.g. resetting
					// an already-empty zone, or a block a prior reset of this
					// same zone already detached): no erase is required, and
					// it was never counted as valid/occupied capacity, so
					// there is no page-count ledger entry to reclaim either.
					continue;
				}

				if (pbke->Ongoing_erase_operations.find(block_id) != pbke->Ongoing_erase_operations.end()) {
					// Already mid-erase from detaching this same block on a
					// previous reset of this zone whose physical erase has
					// not completed yet (the zone was refilled and reset
					// again before then) -- do not submit a second erase for
					// the same physical block concurrently.
					continue;
				}

				/* Reclaim this block's logical capacity now, at the LOGICAL
				 * reset point, not at physical erase completion.
				 * Free_pages_count/Valid_pages_count are a capacity-
				 * accounting ledger, independent of Free_block_pool (the
				 * physical allocator, correctly held back until the erase
				 * actually completes, below). ZNS never invalidates a page
				 * within a live zone -- every zone write is sequential and
				 * write-once, so a page is simply "written" or not, never
				 * marked invalid -- so this block's Invalid_page_count is
				 * always 0 and every one of its written pages is still
				 * counted "valid" here; AddErasedBlockToPool's own
				 * Invalid-page reclaim at erase completion is therefore a
				 * no-op for it; without this adjustment here, Valid_pages_count
				 * would never shrink and Free_pages_count would never
				 * recover across repeated reset/refill cycles of the same
				 * zone, eventually tripping checkBookkeepingCorrectness's
				 * "ran out of free pages" check even though the physical
				 * blocks involved are genuinely being reclaimed and reused. */
				pbke->Valid_pages_count -= block->Current_page_write_index;
				pbke->Free_pages_count += block->Current_page_write_index;

				GCWLStarted(addr);
				pbke->Ongoing_erase_operations.insert(block_id);

				NVMTransactionFlashER* erase_tr = new NVMTransactionFlashER(
					Transaction_Source_Type::GC_WL, block->Stream_id, addr);
				block->Erase_transaction = erase_tr;
				tsu->SubmitTransaction(erase_tr);
			}
		}

		tsu->Schedule();
	}

	NVM::FlashMemory::PhysicalPageAddress FlashBlockManagerZNS::decodePhysicalAddress(unsigned int zone_id, unsigned int plane_index) const
	{
		unsigned int stripe_channels = zns_config_->StripeChannels();
		unsigned int stripe_chips = zns_config_->StripeChips();
		unsigned int stripe_dies = zns_config_->StripeDies();
		unsigned int stripe_planes = zns_config_->StripePlanes();

		unsigned int channel_base, chip_base, die_base, plane_base;
		zns_config_->GroupBaseForZone(zone_id, channel_base, chip_base, die_base, plane_base);

		NVM::FlashMemory::PhysicalPageAddress address;
		address.ChannelID = channel_base + (plane_index % stripe_channels);
		address.ChipID = chip_base + ((plane_index / stripe_channels) % stripe_chips);
		address.DieID = die_base + ((plane_index / (stripe_channels * stripe_chips)) % stripe_dies);
		address.PlaneID = plane_base + ((plane_index / (stripe_channels * stripe_chips * stripe_dies)) % stripe_planes);
		return address;
	}
}
