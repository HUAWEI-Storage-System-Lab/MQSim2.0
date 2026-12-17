#include <cmath>
#include <assert.h>
#include <stdexcept>

#include <limits>
#include "AddressMappingUnitPageLevel.h"
#include "TSUBase.h"
#include "Stats.h"
#include "../utils/LogicalAddressPartitioningUnit.h"

namespace SSD_Components
{
	CachedMappingTable::CachedMappingTable(unsigned int capacity) : capacity(capacity)
	{
	}

	CachedMappingTable::~CachedMappingTable()
	{
		auto entry = addressMap.begin();
		while (entry != addressMap.end()) {
			delete (*entry).second;
			addressMap.erase(entry++);
		}
	}

	inline bool CachedMappingTable::Exists(const stream_id_type streamID, const LPA_type lpa)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", MISS")
				return false;
		}
		if (it->second->Status != CMTEntryStatus::VALID) {
			DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", MISS")
			return false;
		}

		DEBUG("Address mapping table query - Stream ID:" << streamID << ", LPA:" << lpa << ", HIT")
		return true;
	}

	PPA_type CachedMappingTable::RetrievePpa(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);
		lruList.splice(lruList.begin(), lruList, it->second->listPtr);
		
		return it->second->PPA;
	}

	page_status_type CachedMappingTable::GetBitmapVectorOfWrittenSectors(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);

		return it->second->WrittenStateBitmap;
	}

	void CachedMappingTable::UpdateMappingInfo(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const page_status_type pageWriteState, uint16_t reclaimGroupId, uint16_t reclaimUnitId)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		assert(it != addressMap.end());
		assert(it->second->Status == CMTEntryStatus::VALID);
		it->second->PPA = ppa;
		it->second->WrittenStateBitmap = pageWriteState;
		it->second->Dirty = true;
		it->second->Stream_id = streamID;
		it->second->reclaimGroupId = reclaimGroupId;
		it->second->reclaimUnitId = reclaimUnitId;
		DEBUG("Address mapping table update entry - Stream ID:" << streamID << ", LPA:" << lpa << ", PPA:" << ppa)
	}

	void CachedMappingTable::InsertNewMappingInfo(const stream_id_type streamID, const LPA_type lpa, const PPA_type ppa, const unsigned long long pageWriteState, uint16_t reclaimGroupId, uint16_t reclaimUnitId)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			throw std::logic_error("No slot is reserved!");
		}

		it->second->Status = CMTEntryStatus::VALID;
		it->second->PPA = ppa;
		it->second->WrittenStateBitmap = pageWriteState;
		it->second->Dirty = false;
		it->second->Stream_id = streamID;
		it->second->reclaimGroupId = reclaimGroupId;
		it->second->reclaimUnitId = reclaimUnitId;
		DEBUG("Address mapping table insert entry - Stream ID:" << streamID << ", LPA:" << lpa << ", PPA:" << ppa)
	}
	bool CachedMappingTable::IsSlotReservedForLpnAndWaiting(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		if (it != addressMap.end()) {
			if (it->second->Status == CMTEntryStatus::WAITING) {
				return true;
			}
		}

		return false;
	}

	inline bool CachedMappingTable::CheckFreeSlotAvailability()
	{
		return addressMap.size() < capacity;
	}
	
	void CachedMappingTable::ReserveSlotForLpn(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);

		if (addressMap.find(key) != addressMap.end()) {
			throw std::logic_error("Duplicate lpa insertion into CMT!");
		}
		if (addressMap.size() >= capacity) {
			throw std::logic_error("CMT overfull!");
		}

		CMTSlotType* cmtEnt = new CMTSlotType();
		cmtEnt->Dirty = false;
		cmtEnt->Stream_id = streamID;
		lruList.push_front(std::pair<LPA_type, CMTSlotType*>(key, cmtEnt));
		cmtEnt->Status = CMTEntryStatus::WAITING;
		cmtEnt->listPtr = lruList.begin();
		addressMap[key] = cmtEnt;
	}

	/* N-62.  A WAITING entry is a RESERVATION: a slot held for an LPA whose mapping
	 * page is being read from flash right now.  Three things point at it and nothing
	 * else -- the `ArrivingMappingEntries` record for the fetch, every transaction
	 * parked in `Waiting_unmapped_{read,program}_transactions` for that LPA, and the
	 * in-flight mapping read itself -- and the slot is the only thing that binds them
	 * together.  `InsertNewMappingInfo`, the sole way a reservation is discharged,
	 * says so itself: it throws "No slot is reserved!" when the slot has gone.
	 *
	 * This function used to take `lruList.back()` whatever its state.  A reservation
	 * is inserted at the LRU FRONT, but every unrelated `RetrievePpa` splices another
	 * entry ahead of it, so under churn a reservation reaches the tail and was evicted
	 * while its read was still outstanding.  Nothing was notified: the arrival record,
	 * the waiters and the flash read all survived, pointing at a slot that no longer
	 * existed.  When the read completed, `IsSlotReservedForLpnAndWaiting` was false,
	 * the handler consumed the arrival without releasing anything, and those
	 * transactions waited forever.  Measured on a non-FDP, 256-block, no-GC-pressure
	 * cell at 2000 requests: 98 orphaned waiters at 8 CMT slots, 469 at 1 slot, and
	 * exactly zero at 64 slots -- orphaning tracked WAITING eviction one for one.
	 *
	 * The repair is not to recover from the eviction but to make it impossible.  No
	 * caller in this repository has any semantics for evicting a reservation: all
	 * seven test `evictedItem.Dirty` and write the slot's PPA back to the GMT, and a
	 * reservation's PPA is uninitialised and its Dirty always false, so it was
	 * discarded silently.  Nor could any caller cope: there is no mechanism anywhere
	 * to cancel an in-flight mapping read, redirect its completion, or move a
	 * reservation to another slot.
	 *
	 * Selection, and only selection, changes.  WAITING entries stay in the LRU list at
	 * the position they already hold, so an entry that later becomes VALID has exactly
	 * the age it has today; the victim is simply the least-recently-used entry that is
	 * not one.  Everything downstream -- the Dirty test, the GMT update, the writeback
	 * -- is untouched, so clean and dirty VALID eviction are bit-for-bit as before. */
	bool CachedMappingTable::EvictOneSlot(LPA_type& lpa, CMTSlotType& evictedItem)
	{
		assert(addressMap.size() > 0);
		for (auto reverse_itr = lruList.rbegin(); reverse_itr != lruList.rend(); ++reverse_itr) {
			if (reverse_itr->second->Status == CMTEntryStatus::WAITING) {
				continue;
			}
			const auto victim = std::prev(reverse_itr.base());
			addressMap.erase(victim->first);
			lpa = UNIQUE_KEY_TO_LPN(victim->second->Stream_id, victim->first);
			evictedItem = *victim->second;
			delete victim->second;
			lruList.erase(victim);

			return true;
		}

		return false;
	}

	bool CachedMappingTable::HasEvictableSlot()
	{
		for (auto& entry : lruList) {
			if (entry.second->Status != CMTEntryStatus::WAITING) {
				return true;
			}
		}

		return false;
	}

	bool CachedMappingTable::IsDirty(const stream_id_type streamID, const LPA_type lpa)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpa);
		auto it = addressMap.find(key);
		if (it == addressMap.end())
		{
			throw std::logic_error("The requested slot does not exist!");
		}

		return it->second->Dirty;
	}

	void CachedMappingTable::MakeClean(const stream_id_type streamID, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(streamID, lpn);
		auto it = addressMap.find(key);
		if (it == addressMap.end()) {
			throw std::logic_error("The requested slot does not exist!");
		}

		it->second->Dirty = false;
	}

	AddressMappingDomain::AddressMappingDomain(
            unsigned int allocatedCmtSize,
            unsigned int cmt_entry_size,
            unsigned int no_of_translation_entries_per_page,
            CachedMappingTable* CMT,
            Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
            flash_channel_ID_type* channel_ids,
            unsigned int channel_no,
            flash_chip_ID_type* chip_ids,
            unsigned int chip_no,
            flash_die_ID_type* die_ids,
            unsigned int die_no,
            flash_plane_ID_type* plane_ids,
            unsigned int plane_no,
            PPA_type total_physical_sectors_no,
            LHA_type total_logical_sectors_no,
            unsigned int sectors_no_per_page)
            : CMT_entry_size(cmt_entry_size),
              Translation_entries_per_page(no_of_translation_entries_per_page),
              No_of_inserted_entries_in_preconditioning(0),
              PlaneAllocationScheme(PlaneAllocationScheme),
              Channel_no(channel_no),
              Chip_no(chip_no),
              Die_no(die_no),
              Plane_no(plane_no)
	{
		Total_physical_pages_no = total_physical_sectors_no / sectors_no_per_page;
		max_logical_sector_address = total_logical_sectors_no;
		availableLogicalPageNo = (max_logical_sector_address / sectors_no_per_page) + (max_logical_sector_address % sectors_no_per_page == 0? 0 : 1);
		if (availableLogicalPageNo == 0) {
			PRINT_ERROR("AddressMappingDomain has zero logical pages. Check stream resource partitioning (Channel/Chip/Die/Plane IDs).")
		}
		
		Channel_ids = new flash_channel_ID_type[channel_no];
		for (flash_channel_ID_type cid = 0; cid < channel_no; cid++) {
			Channel_ids[cid] = channel_ids[cid];
		}
		
		Chip_ids = new flash_chip_ID_type[chip_no];
		for (flash_chip_ID_type cid = 0; cid < chip_no; cid++) {
			Chip_ids[cid] = chip_ids[cid];
		}
		
		Die_ids = new flash_die_ID_type[die_no];
		for (flash_die_ID_type did = 0; did < die_no; did++) {
			Die_ids[did] = die_ids[did];
		}
		
		Plane_ids = new flash_plane_ID_type[plane_no];
		for (flash_plane_ID_type pid = 0; pid < plane_no; pid++) {
			Plane_ids[pid] = plane_ids[pid];
		}

		GlobalMappingTable = new GMTEntryType[availableLogicalPageNo];
		for (unsigned int i = 0; i < availableLogicalPageNo; i++) {
			GlobalMappingTable[i].PPA = NO_PPA;
			GlobalMappingTable[i].reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
			GlobalMappingTable[i].reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
			GlobalMappingTable[i].WrittenStateBitmap = UNWRITTEN_LOGICAL_PAGE;
			GlobalMappingTable[i].TimeStamp = 0;
		}

		//If CMT is nullptr, then each address mapping domain should create its own CMT
		if (CMT == nullptr) {
			//Each flow (address mapping domain) has its own CMT, so CMT is created here in the constructor
			this->CMT = new CachedMappingTable(allocatedCmtSize);
		} else {
			//The entire CMT space is shared among concurrently running flows (i.e., address mapping domains of all flow)
			this->CMT = CMT;
		}

		/* N-58.  This member is the INCLUSIVE MAXIMUM VALID MVPN, not a page count.  An
		 * MVPN is lpa / Translation_entries_per_page and the highest valid LPA is
		 * availableLogicalPageNo - 1, so the largest MVPN any legal access can produce is
		 * floor((L - 1) / E).  It used to be floor(L / E), which equals that only when L is
		 * NOT an exact multiple of E; at an exact multiple it was one PAST the highest valid
		 * index.  One name with two meanings is why some consumers read it as a count.
		 * The zero-logical-page check above has already rejected L == 0, so the subtraction
		 * cannot wrap on this unsigned value.  The directory therefore holds exactly
		 * Total_translation_pages_no + 1 entries, which is also ceil(L / E), the number of
		 * translation pages the device needs. */
		Total_translation_pages_no = MVPN_type((availableLogicalPageNo - 1) / Translation_entries_per_page);
		GlobalTranslationDirectory = new GTDEntryType[Total_translation_pages_no + 1];
		for (MVPN_type i = 0; i <= Total_translation_pages_no; i++) {
			GlobalTranslationDirectory[i].MPPN = (MPPN_type)NO_MPPN;
			GlobalTranslationDirectory[i].reclaimGroupId = FDPPlacementIdentifierType::INVALID_VALUE;
			GlobalTranslationDirectory[i].reclaimUnitId = FDPPlacementIdentifierType::INVALID_VALUE;
			GlobalTranslationDirectory[i].TimeStamp = INVALID_TIME_STAMP;
		}
	}

	AddressMappingDomain::~AddressMappingDomain()
	{
		delete CMT;
		delete[] GlobalMappingTable;
		delete[] GlobalTranslationDirectory;

		auto read_entry = Waiting_unmapped_read_transactions.begin();
		while (read_entry != Waiting_unmapped_read_transactions.end()) {
			delete read_entry->second;
			Waiting_unmapped_read_transactions.erase(read_entry++);
		}

		auto entry_write = Waiting_unmapped_program_transactions.begin();
		while (entry_write != Waiting_unmapped_program_transactions.end()) {
			delete entry_write->second;
			Waiting_unmapped_program_transactions.erase(entry_write++);
		}

		delete[] Channel_ids;
		delete[] Chip_ids;
		delete[] Die_ids;
		delete[] Plane_ids;
	}

	inline void AddressMappingDomain::UpdateMappingInfo(
		const bool ideal_mapping,
		const stream_id_type stream_id,
		const LPA_type lpa,
		const PPA_type ppa,
		const page_status_type page_status_bitmap,
		const uint16_t reclaimGroupId,
		const uint16_t reclaimUnitId)
	{
        GlobalMappingTable[lpa].PPA = ppa;
		GlobalMappingTable[lpa].reclaimGroupId = reclaimGroupId;
		GlobalMappingTable[lpa].reclaimUnitId = reclaimUnitId;
        GlobalMappingTable[lpa].WrittenStateBitmap = page_status_bitmap;
        GlobalMappingTable[lpa].TimeStamp = CurrentTimeStamp;

		/* N-63.  The GMT above has the new mapping either way.  A reservation holds no
		 * mapping to update and must not be disturbed: the arrival that fulfils it will
		 * install what was just written here. */
		if (!ideal_mapping && !MappingReservationInFlight(ideal_mapping, stream_id, lpa)) {
			CMT->UpdateMappingInfo(stream_id, lpa, ppa, page_status_bitmap, reclaimGroupId, reclaimUnitId);
		}
	}

	inline page_status_type AddressMappingDomain::GetPageStatus(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
        //return GlobalMappingTable[lpa].WrittenStateBitmap;

		//N-63: while a reservation is outstanding the GMT is authoritative; see GetPpa.
		if (ideal_mapping || MappingReservationInFlight(ideal_mapping, stream_id, lpa)) {
			return GlobalMappingTable[lpa].WrittenStateBitmap;
		} else {
			return CMT->GetBitmapVectorOfWrittenSectors(stream_id, lpa);
		}
	}

	/* N-63.  A CMT slot in WAITING state is a RESERVATION: it holds no mapping yet,
	 * and N-62 pins it until its in-flight mapping read lands.  `MappingEntryAccessible`
	 * is `CMT->Exists`, which is false for a reservation as well as for an absent entry,
	 * so a caller that only knows "not accessible" cannot tell the two apart -- and the
	 * garbage-collection relocation path, which handled only the absent case, would
	 * reserve a SECOND slot for the same LPA ("Duplicate lpa insertion into CMT!") or
	 * reach `RetrievePpa` on a slot that is not VALID.
	 *
	 * While a reservation is outstanding the GLOBAL MAPPING TABLE is authoritative, and
	 * it is authoritative by construction rather than by convention: the arrival handler
	 * fulfils a reservation with `InsertNewMappingInfo(..., GlobalMappingTable[lpa].PPA,
	 * GlobalMappingTable[lpa].WrittenStateBitmap, ...)`, so what the mapping read
	 * "returns" IS the GMT.  Reading and writing the GMT during the reservation's
	 * lifetime therefore needs no dependency transfer: the pending arrival will install
	 * exactly what was written, release its waiters once, and the reservation stays
	 * pinned and untouched throughout.
	 *
	 * This widens no contract.  Every path that works today holds a VALID entry and is
	 * unaffected; an ABSENT entry still reaches `RetrievePpa` and still asserts, which
	 * is the residency check N-60 relies on. */
	inline bool AddressMappingDomain::MappingReservationInFlight(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
		return !ideal_mapping && CMT->IsSlotReservedForLpnAndWaiting(stream_id, lpa);
	}

	inline PPA_type AddressMappingDomain::GetPpa(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
		if (lpa >= availableLogicalPageNo) {
			PRINT_ERROR("LPA out of range in GetPpa: lpa=" << lpa << ", availableLogicalPageNo=" << availableLogicalPageNo)
		}
		if (ideal_mapping || MappingReservationInFlight(ideal_mapping, stream_id, lpa)) {
			return GlobalMappingTable[lpa].PPA;
		} else {
			return CMT->RetrievePpa(stream_id, lpa);
		}
	}

	inline PPA_type AddressMappingDomain::GetPpaForPreconditioning(const stream_id_type, const LPA_type lpa)
	{
		return GlobalMappingTable[lpa].PPA;
	}

	inline bool AddressMappingDomain::MappingEntryAccessible(const bool ideal_mapping, const stream_id_type stream_id, const LPA_type lpa)
	{
		if (ideal_mapping) {
			return true;
		} else {
			return CMT->Exists(stream_id, lpa);
		}
	}


    AddressMappingUnitPageLevel::AddressMappingUnitPageLevel(
		const sim_object_id_type& id,
		FTL* ftl,
		NVMPHYONFI* flash_controller,
		FlashBlockManagerBase* block_manager,
		bool ideal_mapping_table,
		unsigned int cmt_capacity_in_byte,
		Flash_Plane_Allocation_Scheme_Type PlaneAllocationScheme,
		unsigned int concurrent_stream_no,
		unsigned int channel_count,
		unsigned int chipsPerChannel,
		unsigned int die_no_per_chip,
		unsigned int plane_no_per_die,
		std::vector<std::vector<flash_channel_ID_type>> stream_channel_ids,
		std::vector<std::vector<flash_chip_ID_type>> stream_chip_ids,
		std::vector<std::vector<flash_die_ID_type>> stream_die_ids,
		std::vector<std::vector<flash_plane_ID_type>> stream_plane_ids,
		unsigned int Block_no_per_plane,
		unsigned int Page_no_per_block,
		unsigned int SectorsPerPage,
		unsigned int PageSizeInByte,
		double Overprovisioning_ratio,
		bool fdpEnabled,
		DeviceStats& device_stats,
		const Utils::LogicalAddressPartition& address_partition,
		CMT_Sharing_Mode sharing_mode,
		bool fold_large_addresses,
		bool pslc_enabled,
		unsigned int pslc_reservation_percent,
		Flash_Technology_Type flash_technology)
		: AddressMappingUnitBase(
			id,
			ftl,
			flash_controller,
			block_manager,
			ideal_mapping_table,
			concurrent_stream_no,
			channel_count,
			chipsPerChannel,
			die_no_per_chip,
			plane_no_per_die,
			Block_no_per_plane,
			Page_no_per_block,
			SectorsPerPage,
			PageSizeInByte,
			Overprovisioning_ratio,
			device_stats,
			sharing_mode,
			fold_large_addresses,
			pslc_enabled,
			pslc_reservation_percent,
			flash_technology),
		  address_partition_(address_partition),
		  fdpEnabled_(fdpEnabled)
	{
		domains = new AddressMappingDomain*[no_of_input_streams];

		Read_transactions_for_overfull_planes = new std::list<NVMTransactionFlashRD*>***[channel_count];
		Write_transactions_for_overfull_planes = new std::list<NVMTransactionFlashWR*>***[channel_count];
		for (unsigned int channel_id = 0; channel_id < channel_count; channel_id++) {
			Read_transactions_for_overfull_planes[channel_id] = new std::list<NVMTransactionFlashRD*>**[chipsPerChannel];
					Write_transactions_for_overfull_planes[channel_id] = new std::list<NVMTransactionFlashWR*>**[chipsPerChannel];
			for (unsigned int chip_id = 0; chip_id < chipsPerChannel; chip_id++) {
				Read_transactions_for_overfull_planes[channel_id][chip_id] = new std::list<NVMTransactionFlashRD*>*[die_no_per_chip];
					Write_transactions_for_overfull_planes[channel_id][chip_id] = new std::list<NVMTransactionFlashWR*>*[die_no_per_chip];
				for (unsigned int die_id = 0; die_id < die_no_per_chip; die_id++) {
					Read_transactions_for_overfull_planes[channel_id][chip_id][die_id] = new std::list<NVMTransactionFlashRD*>[plane_no_per_die];
					Write_transactions_for_overfull_planes[channel_id][chip_id][die_id] = new std::list<NVMTransactionFlashWR*>[plane_no_per_die];
				}
			}
		}

		flash_channel_ID_type* channel_ids = nullptr;
		flash_channel_ID_type* chip_ids = nullptr;
		flash_channel_ID_type* die_ids = nullptr;
		flash_channel_ID_type* plane_ids = nullptr;
		for (unsigned int domainID = 0; domainID < no_of_input_streams; domainID++) {
			/* Since we want to have the same mapping table entry size for all streams, the entry size
			*  is calculated at this level and then pass it to the constructors of mapping domains
			* entry size = sizeOf(lpa) + sizeOf(ppn) + sizeOf(bit vector that shows written sectors of a page)
			*/
			CMT_entry_size = (unsigned int)std::ceil(((2 * std::log2(total_physical_pages_no)) + sector_no_per_page) / 8);
			//In GTD we do not need to store lpa
			GTD_entry_size = (unsigned int)std::ceil((std::log2(total_physical_pages_no) + sector_no_per_page) / 8);
			no_of_translation_entries_per_page = (SectorsPerPage * SECTOR_SIZE_IN_BYTE) / GTD_entry_size;

			CachedMappingTable* sharedCMT = nullptr;
			unsigned int per_stream_cmt_capacity = 0;
			_totalCmtCapacity = cmt_capacity_in_byte / CMT_entry_size;
			/* Ideal_Mapping_Table bypasses the real CMT's own hit/miss accounting, so
			 * a degenerate (zero-entry) capacity is harmless there. A non-ideal
			 * configuration with zero usable entries is a configuration mistake --
			 * this is the first point where it is actually knowable, since
			 * CMT_entry_size depends on flash geometry the parser alone does not have. */
			if (!ideal_mapping_table && _totalCmtCapacity == 0) {
				PRINT_ERROR("CMT_Capacity=" << cmt_capacity_in_byte << " bytes resolves to zero usable "
					"mapping entries at " << CMT_entry_size << " bytes/entry for this geometry; "
					"increase CMT_Capacity or set Ideal_Mapping_Table=true")
			}
			switch (sharing_mode) {
				case CMT_Sharing_Mode::SHARED:
					per_stream_cmt_capacity = _totalCmtCapacity;
					sharedCMT = new CachedMappingTable(_totalCmtCapacity);
					break;
				case CMT_Sharing_Mode::EQUAL_SIZE_PARTITIONING:
					per_stream_cmt_capacity = _totalCmtCapacity / no_of_input_streams;
					if (!ideal_mapping_table && per_stream_cmt_capacity == 0) {
						PRINT_ERROR("CMT_Capacity partitioned equally across " << no_of_input_streams <<
							" streams leaves at least one stream with zero usable mapping entries; "
							"increase CMT_Capacity, reduce the stream count, or use CMT_Sharing_Mode=SHARED")
					}
					break;
			}


			channel_ids = new flash_channel_ID_type[stream_channel_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_channel_ids[domainID].size(); i++) {
				if (stream_channel_ids[domainID][i] < channel_count) {
					channel_ids[i] = stream_channel_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid channel ID specified for I/O flow " << domainID);
				}
			}

			chip_ids = new flash_channel_ID_type[stream_chip_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_chip_ids[domainID].size(); i++) {
				if (stream_chip_ids[domainID][i] < chipsPerChannel) {
					chip_ids[i] = stream_chip_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid chip ID specified for I/O flow " << domainID);
				}
			}

			die_ids = new flash_channel_ID_type[stream_die_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_die_ids[domainID].size(); i++) {
				if (stream_die_ids[domainID][i] < die_no_per_chip) {
					die_ids[i] = stream_die_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid die ID specified for I/O flow " << domainID);
				}
			}

			plane_ids = new flash_channel_ID_type[stream_plane_ids[domainID].size()];
			for (unsigned int i = 0; i < stream_plane_ids[domainID].size(); i++) {
				if (stream_plane_ids[domainID][i] < plane_no_per_die) {
					plane_ids[i] = stream_plane_ids[domainID][i];
				} else {
					PRINT_ERROR("Invalid plane ID specified for I/O flow " << domainID);
				}
			}

			domains[domainID] = new AddressMappingDomain(per_stream_cmt_capacity, CMT_entry_size, no_of_translation_entries_per_page,
				sharedCMT,
				PlaneAllocationScheme,
				channel_ids, (unsigned int)(stream_channel_ids[domainID].size()), chip_ids, (unsigned int)(stream_chip_ids[domainID].size()), die_ids, 
				(unsigned int)(stream_die_ids[domainID].size()), plane_ids, (unsigned int)(stream_plane_ids[domainID].size()),
				address_partition_.PDACountAllocateToFlow(domainID), address_partition_.LHACountAllocateToFlowFromDeviceView(domainID),
				sector_no_per_page);
			delete[] channel_ids;
			delete[] chip_ids;
			delete[] die_ids;
			delete[] plane_ids;
		}
	}

	AddressMappingUnitPageLevel::~AddressMappingUnitPageLevel()
	{
		for (unsigned int i = 0; i < no_of_input_streams; i++) {
			delete domains[i];
		}
		delete[] domains;

		for (unsigned int channel_id = 0; channel_id < _channelCount; channel_id++) {
			for (unsigned int chip_id = 0; chip_id < _chipsPerChannel; chip_id++) {
				for (unsigned int die_id = 0; die_id < _diesPerChip; die_id++) {
					delete[] Write_transactions_for_overfull_planes[channel_id][chip_id][die_id];
					delete[] Read_transactions_for_overfull_planes[channel_id][chip_id][die_id];
				}
				delete[] Write_transactions_for_overfull_planes[channel_id][chip_id];
					delete[] Read_transactions_for_overfull_planes[channel_id][chip_id];
			}
			delete[] Write_transactions_for_overfull_planes[channel_id];
					delete[] Read_transactions_for_overfull_planes[channel_id];
		}
		delete[] Write_transactions_for_overfull_planes;
					delete[] Read_transactions_for_overfull_planes;
	}

	void AddressMappingUnitPageLevel::SetupTriggers()
	{
		SimObject::SetupTriggers();
		flash_controller->ConnectToTransactionServicedSignal(handleTransactionServicedSignalFromPHY, this);
	}

	void AddressMappingUnitPageLevel::StartSimulation()
	{
		StoreMappingTableOnFlashAtStart();
	}

	void AddressMappingUnitPageLevel::ValidateSimulationConfig()
	{
	}

	void AddressMappingUnitPageLevel::ExecuteSimulatorEvent(MQSimEngine::SimEvent*)
	{
	}

	void AddressMappingUnitPageLevel::StoreMappingTableOnFlashAtStart()
	{
		if (mapping_table_stored_on_flash) {
			return;
		}

		//Since address translation functions work on flash transactions
		NVMTransactionFlashWR* dummy_tr = new NVMTransactionFlashWR(
			Transaction_Source_Type::MAPPING,
			0,
			0,
			NO_LPA,
			0,
			nullptr,
			*(block_manager->DefaultFDPInfo()),
			0,
			nullptr,
			0,
			0);

		for (unsigned int stream_id = 0; stream_id < no_of_input_streams; stream_id++) {
			dummy_tr->Stream_id = stream_id;
			/* N-58.  Inclusive: Total_translation_pages_no is the highest valid MVPN, so this
			 * stores exactly ceil(L / E) pages -- the whole mapping table, including the final
			 * partial one.  An exclusive bound left that last page unwritten. */
			for (MVPN_type translation_page_id = 0; translation_page_id <= domains[stream_id]->Total_translation_pages_no; translation_page_id++) {
				dummy_tr->LPA = (LPA_type)translation_page_id;
				allocatePlaneForTranslationWrite(dummy_tr);
				allocatePageInPlaneForTranslationWrite(dummy_tr, (MVPN_type)dummy_tr->LPA, false);
				flash_controller->ChangeFlashPageStatusForPreconditioning(dummy_tr->address, dummy_tr->LPA);
				block_manager->ProgramTransactionServiced(dummy_tr->address);
			}
		}
		// dummy_tr is a purely local, reused scratch transaction: every callee
		// above either copies out its current field VALUES (address, LPA,
		// Stream_id) or writes fields back onto it for the next iteration to
		// read; none of them store this pointer anywhere that outlives this
		// function (confirmed directly in FlashBlockManagerMultiStream's and
		// FlashBlockManagerFDP's own AllocateBlockPageForAddrTranslationWrite).
		delete dummy_tr;
		mapping_table_stored_on_flash = true;
	}

	int AddressMappingUnitPageLevel::LoadCMTPreconditioning(stream_id_type stream_id, LPA_type lpa)
	{
		if (domains[stream_id]->GlobalMappingTable[lpa].PPA == NO_PPA) {
			PRINT_ERROR("Touching an unallocated logical address in preconditioning!")
		}

		if (domains[stream_id]->CMT->Exists(stream_id, lpa)) {
			return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
		}

		if (domains[stream_id]->CMT->CheckFreeSlotAvailability()) {
			domains[stream_id]->CMT->ReserveSlotForLpn(stream_id, lpa);
			domains[stream_id]->CMT->InsertNewMappingInfo(
				stream_id,
				lpa,
				domains[stream_id]->GlobalMappingTable[lpa].PPA,
				domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap,
				domains[stream_id]->GlobalMappingTable[lpa].reclaimGroupId,
				domains[stream_id]->GlobalMappingTable[lpa].reclaimUnitId);
		} else {
			LPA_type evicted_lpa;
			CMTSlotType evictedItem;
			/* N-62.  Preconditioning inserts fulfilled entries only, so no reservation can
			 * exist here and a victim is always available.  If that ever stops being true
			 * the state is not what this code assumes, so it says so rather than continuing. */
			if (!domains[stream_id]->CMT->EvictOneSlot(evicted_lpa, evictedItem)) {
				PRINT_ERROR("Preconditioning could not evict a CMT entry for stream " << stream_id
					<< ": every entry is a mapping reservation, which preconditioning never creates.")
			}
			domains[stream_id]->CMT->ReserveSlotForLpn(stream_id, lpa);
			domains[stream_id]->CMT->InsertNewMappingInfo(
				stream_id,
				lpa,
				domains[stream_id]->GlobalMappingTable[lpa].PPA,
				domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap,
				domains[stream_id]->GlobalMappingTable[lpa].reclaimGroupId,
				domains[stream_id]->GlobalMappingTable[lpa].reclaimUnitId);
		}
		domains[stream_id]->No_of_inserted_entries_in_preconditioning++;
		
		return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
	}

	unsigned int AddressMappingUnitPageLevel::GetCmtUsage(stream_id_type stream_id)
	{
		return domains[stream_id]->No_of_inserted_entries_in_preconditioning;
	}

	void AddressMappingUnitPageLevel::AssignPpaAndDispatch(const std::list<NVMTransaction*>& transactionList)
	{
		for (std::list<NVMTransaction*>::const_iterator it = transactionList.begin();
			it != transactionList.end(); ) {
			/* Only a WRITE waits for a GC barrier. A page being relocated is intact at its old
			 * address until the block's erase, and the erase is issued only after every copy has
			 * completed, so a READ is served from wherever the mapping points right now -- which
			 * is what a controller does. Parking reads made a read's latency scale with the GC
			 * copies in flight, a penalty a real device does not pay.
			 *
			 * Ported from commit f18d9a97073d. */
			if ((*it)->type == Transaction_Type::WRITE
				&& isLpaLockedForGc((*it)->Stream_id, ((NVMTransactionFlash*)(*it))->LPA)) {
				//iterator should be post-incremented since the iterator may be deleted from list
				manageUserTransactionFacingBarrier((NVMTransactionFlash*)*(it++));
			} else {
				queryCmt((NVMTransactionFlash*)(*it++));
			}
		}

		if (transactionList.size() > 0) {
			_ftl->TSU->PrepareForTransactionSubmit();
			for (std::list<NVMTransaction*>::const_iterator it = transactionList.begin();
				it != transactionList.end(); it++) {
				if (((NVMTransactionFlash*)(*it))->physicalAddressDetermined) {
					_ftl->TSU->SubmitTransaction(static_cast<NVMTransactionFlash*>(*it));
					if (((NVMTransactionFlash*)(*it))->type == Transaction_Type::WRITE) {
						if (((NVMTransactionFlashWR*)(*it))->RelatedRead != nullptr) {
							_ftl->TSU->SubmitTransaction(((NVMTransactionFlashWR*)(*it))->RelatedRead);
						}
					}
				}
			}
			
			_ftl->TSU->Schedule();
		}
	}

	bool AddressMappingUnitPageLevel::queryCmt(NVMTransactionFlash* transaction)
	{
		stream_id_type stream_id = transaction->Stream_id;
		device_stats_.total_CMT_queries++;
		device_stats_.total_CMT_queries_per_stream[stream_id]++;

		if (domains[stream_id]->MappingEntryAccessible(_idealMappingTable, stream_id, transaction->LPA))//Either limited or unlimited CMT
		{
			device_stats_.CMT_hits_per_stream[stream_id]++;
			device_stats_.CMT_hits++;
			if (transaction->type == Transaction_Type::READ) {
				device_stats_.total_readTR_CMT_queries_per_stream[stream_id]++;
				device_stats_.total_readTR_CMT_queries++;
				device_stats_.readTR_CMT_hits_per_stream[stream_id]++;
				device_stats_.readTR_CMT_hits++;
			} else {
				//This is a write transaction
				device_stats_.total_writeTR_CMT_queries++;
				device_stats_.total_writeTR_CMT_queries_per_stream[stream_id]++;
				device_stats_.writeTR_CMT_hits++;
				device_stats_.writeTR_CMT_hits_per_stream[stream_id]++;
			}

			if (translateLpaToPpa(stream_id, transaction)) {
				return true;
			} else {
				mangeUnsuccessfulTranslation(transaction);
				return false;
			}
		} else {//Limited CMT
			//Maybe we can catch mapping data from an on-the-fly write back request
			const MappingEntryRequestResult request_result = requestMappingEntry(stream_id, transaction->LPA);
			if (request_result == MappingEntryRequestResult::MAPPING_ACCESSIBLE) {
				device_stats_.CMT_miss++;
				device_stats_.CMT_miss_per_stream[stream_id]++;
				if (transaction->type == Transaction_Type::READ) {
					device_stats_.total_readTR_CMT_queries++;
					device_stats_.total_readTR_CMT_queries_per_stream[stream_id]++;
					device_stats_.readTR_CMT_miss++;
					device_stats_.readTR_CMT_miss_per_stream[stream_id]++;
				} else { //This is a write transaction
					device_stats_.total_writeTR_CMT_queries++;
					device_stats_.total_writeTR_CMT_queries_per_stream[stream_id]++;
					device_stats_.writeTR_CMT_miss++;
					device_stats_.writeTR_CMT_miss_per_stream[stream_id]++;
				}
				if (translateLpaToPpa(stream_id, transaction)) {
					return true;
				} else {
					mangeUnsuccessfulTranslation(transaction);
					return false;
				}
			} else {
				if (transaction->type == Transaction_Type::READ) {
					device_stats_.total_readTR_CMT_queries++;
					device_stats_.total_readTR_CMT_queries_per_stream[stream_id]++;
					device_stats_.readTR_CMT_miss++;
					device_stats_.readTR_CMT_miss_per_stream[stream_id]++;
				} else {//This is a write transaction
					device_stats_.total_writeTR_CMT_queries++;
					device_stats_.total_writeTR_CMT_queries_per_stream[stream_id]++;
					device_stats_.writeTR_CMT_miss++;
					device_stats_.writeTR_CMT_miss_per_stream[stream_id]++;
				}

				/* N-62.  Two different dependencies, so two different queues.
				 *
				 * FETCH_IN_FLIGHT means this LPA now owns a CMT reservation and a mapping
				 * page is being read for it; the transaction waits in Waiting_unmapped_*
				 * and its own arrival wakes it, exactly as before.
				 *
				 * NO_EVICTABLE_CMT_SLOT means the opposite: every slot is somebody else's
				 * reservation, so no slot could be taken and NOTHING was started for this
				 * transaction -- no reservation, no ArrivingMappingEntries record, no flash
				 * read.  Parking it in Waiting_unmapped_* would make it wait for an arrival
				 * that does not exist and never will.  It waits for a slot instead, and any
				 * reservation being fulfilled is what frees one. */
				if (request_result == MappingEntryRequestResult::NO_EVICTABLE_CMT_SLOT) {
					domains[stream_id]->Transactions_waiting_for_cmt_slot.push_back(transaction);
				} else if (transaction->type == Transaction_Type::READ) {
					domains[stream_id]->Waiting_unmapped_read_transactions.insert(std::pair<LPA_type, NVMTransactionFlash*>(transaction->LPA, transaction));
				} else {
					domains[stream_id]->Waiting_unmapped_program_transactions.insert(std::pair<LPA_type, NVMTransactionFlash*>(transaction->LPA, transaction));
				}
			}

			return false;
		}
	}

	/*This function should be invoked only if the address translation entry exists in CMT.
	* Otherwise, the call to the CMT->Rerieve_ppa, within this function, will throw an exception.
	*/
	bool AddressMappingUnitPageLevel::translateLpaToPpa(stream_id_type streamID, NVMTransactionFlash* transaction)
	{

		PPA_type ppa = domains[streamID]->GetPpa(_idealMappingTable, streamID, transaction->LPA);

		if (transaction->type == Transaction_Type::READ) {
			if (ppa == NO_PPA) {
				ppa = onlineCreateEntryForReads((NVMTransactionFlashRD*)transaction);
				/* N-61.  Still NO_PPA means no synthetic page was created: the read was
				 * deferred before the rollover and nothing partial was done, so this is an
				 * ordinary unsuccessful translation. */
				if (ppa == NO_PPA) {
					return false;
				}
			}
			transaction->PPA = ppa;
			ppaToAddress(transaction->PPA, transaction->address);
			block_manager->readTransactionIssued(transaction->address);
			transaction->physicalAddressDetermined = true;
			
			return true;
		} else {//This is a write transaction
			allocatePlaneForUserWrite((NVMTransactionFlashWR*)transaction);
			//there are too few free pages remaining only for GC
			if (_ftl->GC_and_WL_Unit->StopServicingWrites(transaction->address)){
				return false;
			}
			allocatePageInPlaneForUserWrite((NVMTransactionFlashWR*)transaction, false);
			transaction->physicalAddressDetermined = true;
			
			return true;
		}
	}

	/* Audits the state preconditioning built for one stream.  Everything checked
	 * here is an invariant the rest of the FTL relies on from its first host
	 * request onwards, so a violation aborts the run rather than being reported.
	 *
	 * Valid physical pages are separated into user data and mapping pages: the
	 * translation pages StoreMappingTableOnFlashAtStart writes are valid pages too,
	 * and the plane counters cannot tell them apart, so the identity that holds is
	 *     valid physical pages == preconditioned logical pages + translation pages
	 * rather than a bare equality with the logical count.
	 *
	 * P2.2 repair.  Two independent defects existed here, both specific to
	 * multi-stream configurations (shared planes, disjoint planes, or merely a
	 * fractional per-plane share -- any config where this stream does not own the
	 * device outright), and neither reachable from a single-stream config, which
	 * is why both survived:
	 *
	 * (1) The old per-LPA bound `ppa >= domain->Total_physical_pages_no` compared a
	 *     DEVICE-GLOBAL PPA (addressToPpa/ppaToAddress number every page from one
	 *     shared origin, the same numbering for every stream) against a PER-STREAM
	 *     CAPACITY COUNT (Total_physical_pages_no is this stream's own *share* of
	 *     pages, not a PPA range, and does not start at the stream's own planes'
	 *     global offset). The two coincide only when a stream's share happens to
	 *     equal the device's full, zero-based range -- true for a lone stream,
	 *     false the moment a plane is shared or a share is fractional. Confirmed by
	 *     reproduction: two DISJOINT-plane streams at nonzero occupancy failed this
	 *     exact check, with no plane ever shared between them.
	 *
	 * (2) The old aggregate `valid_physical_pages` summed
	 *     block_manager->GetValidPagesCount() -- a PLANE-WIDE counter with no
	 *     per-stream attribution -- over every plane this stream's domain touches.
	 *     When a plane is shared, every sibling stream's valid pages (translation
	 *     pages from the one shared StoreMappingTableOnFlashAtStart pass at a
	 *     minimum, and user-data pages from whichever sibling precondition ran
	 *     earlier in the same per-stream loop) are swept into the same count,
	 *     producing a false mismatch even when nothing is actually wrong.
	 *
	 * Both are replaced below with checks scoped to this stream's own ownership,
	 * using state the block manager already tracks per block
	 * (BlockPoolSlotType::Stream_id, set on every write frontier and carried by
	 * every block it hands out; Holds_mapping_data, set by getAFreeBlock and true
	 * only for translation-page frontiers) rather than a plane-wide aggregate or a
	 * capacity count mistaken for a range. Ownership tags are not trusted blindly:
	 * every page counted by ownership below is cross-checked against the PPA sets
	 * the forward per-LPA and per-MVPN loops already built from the mapping table
	 * and translation directory directly, so a block whose Stream_id tag is wrong
	 * but whose content is not a real mapped page (or vice versa) still fails the
	 * check rather than being silently accepted on tag alone. */
	PPA_type AddressMappingUnitPageLevel::VerifyPreconditionedState(stream_id_type stream_id, LPA_type expected_mapped_pages)
	{
		AddressMappingDomain* domain = domains[stream_id];

		// True iff addr's channel/chip/die/plane is one of the (channel, chip, die,
		// plane) combinations this stream's domain was actually configured over --
		// the stream's permitted physical resource set, read from the same arrays
		// the plane-iteration loops below use, not re-derived.
		auto planeIsPermittedForStream = [domain](const NVM::FlashMemory::PhysicalPageAddress& addr) -> bool {
			bool channel_ok = false, chip_ok = false, die_ok = false, plane_ok = false;
			for (unsigned int i = 0; i < domain->Channel_no; i++) {
				if (domain->Channel_ids[i] == addr.ChannelID) { channel_ok = true; break; }
			}
			for (unsigned int i = 0; i < domain->Chip_no; i++) {
				if (domain->Chip_ids[i] == addr.ChipID) { chip_ok = true; break; }
			}
			for (unsigned int i = 0; i < domain->Die_no; i++) {
				if (domain->Die_ids[i] == addr.DieID) { die_ok = true; break; }
			}
			for (unsigned int i = 0; i < domain->Plane_no; i++) {
				if (domain->Plane_ids[i] == addr.PlaneID) { plane_ok = true; break; }
			}
			return channel_ok && chip_ok && die_ok && plane_ok;
		};

		std::set<PPA_type> seen_ppas;
		LPA_type mapped_pages = 0;
		for (LPA_type lpa = 0; lpa < domain->availableLogicalPageNo; lpa++) {
			const PPA_type ppa = domain->GlobalMappingTable[lpa].PPA;
			if (ppa == NO_PPA) {
				if (domain->GlobalMappingTable[lpa].WrittenStateBitmap != UNWRITTEN_LOGICAL_PAGE) {
					PRINT_ERROR("Preconditioning left LPA " << lpa << " of stream " << stream_id
						<< " with no physical page but a non-empty written-state bitmap.")
				}
				continue;
			}
			mapped_pages++;

			// (1a) Valid within the complete physical device geometry -- checked
			// BEFORE any address decoding, so ppaToAddress below never runs on an
			// out-of-range PPA (an unchecked decode could silently fold an invalid
			// PPA into a plausible-looking but wrong address).
			if (ppa >= total_physical_pages_no) {
				PRINT_ERROR("Preconditioning mapped LPA " << lpa << " of stream " << stream_id
					<< " to PPA " << ppa << ", which is outside the device's " << total_physical_pages_no
					<< " physical pages.")
			}
			NVM::FlashMemory::PhysicalPageAddress address;
			ppaToAddress(ppa, address);

			// (1b) The decoded channel/chip/die/plane belongs to this stream's
			// permitted physical resource set.
			if (!planeIsPermittedForStream(address)) {
				PRINT_ERROR("Preconditioning mapped LPA " << lpa << " of stream " << stream_id
					<< " to PPA " << ppa << " (channel " << address.ChannelID << ", chip " << address.ChipID
					<< ", die " << address.DieID << ", plane " << address.PlaneID
					<< "), which is outside this stream's permitted channels/chips/dies/planes.")
			}

			// (1c) The underlying block's own ownership tag agrees with this
			// mapping domain, and it is a user-data block, not a translation one.
			PlaneBookKeepingType* owning_plane = block_manager->GetPlaneBookkeepingEntry(address);
			BlockPoolSlotType& owning_block = owning_plane->Blocks[address.BlockID];
			if (owning_block.Stream_id != stream_id) {
				PRINT_ERROR("Preconditioning mapped LPA " << lpa << " of stream " << stream_id
					<< " to PPA " << ppa << " in block " << address.BlockID
					<< ", but that block's own bookkeeping records it as owned by stream "
					<< owning_block.Stream_id << " instead.")
			}
			if (owning_block.Holds_mapping_data) {
				PRINT_ERROR("Preconditioning mapped LPA " << lpa << " of stream " << stream_id
					<< " to PPA " << ppa << ", but that page's owning block is marked as holding "
					<< "translation data, not user data.")
			}

			if (!seen_ppas.insert(ppa).second) {
				PRINT_ERROR("Preconditioning mapped more than one LPA of stream " << stream_id
					<< " to physical page " << ppa << ". Two logical pages cannot share one current physical page.")
			}

			// (1d) The physical page must name this LPA back.  A one-way mapping
			// survives preconditioning but breaks garbage collection, which reads
			// the page metadata to discover what it is moving.
			LPA_type recorded_lpa = NO_LPA;
			flash_controller->ReadMemoryStatusPreconditioning(&address, &recorded_lpa);
			if (recorded_lpa != lpa) {
				PRINT_ERROR("Physical page " << ppa << " is mapped from LPA " << lpa << " of stream "
					<< stream_id << " but its own metadata names LPA " << recorded_lpa << ".")
			}
		}

		if (mapped_pages != expected_mapped_pages) {
			PRINT_ERROR("Preconditioning was asked to populate " << expected_mapped_pages
				<< " logical pages for stream " << stream_id << " but the mapping table holds "
				<< mapped_pages << ". Silent degradation of requested occupancy is not allowed.")
		}

		/* Translation pages: valid physical pages that hold mapping data, not user
		 * data. Counted from the global translation directory, which is already
		 * per-domain (so this count was never the buggy side of the old aggregate
		 * check) -- but now given the SAME per-entry rigor as the data-page loop
		 * above: full-geometry bound, permitted-plane membership, block ownership
		 * (this time requiring Holds_mapping_data == true, the opposite of the
		 * data-page check), no duplicate PPA, and a reverse-mapping check against
		 * the same per-page metadata slot ChangeFlashPageStatusForPreconditioning
		 * writes the MVPN into (confirmed from source: both data and translation
		 * preconditioning writes route through FlashChip::ChangeMemoryStatusPreconditioning,
		 * the same Metadata.LPA field, so reading it back for a translation PPA and
		 * comparing against the MVPN is exactly as meaningful as the data-page
		 * check comparing against the LPA). */
		PPA_type translation_pages = 0;
		std::set<PPA_type> seen_translation_ppas;
		for (MVPN_type mvpn = 0; mvpn <= domain->Total_translation_pages_no; mvpn++) {
			const MPPN_type mppn = domain->GlobalTranslationDirectory[mvpn].MPPN;
			if (mppn == NO_MPPN) {
				continue;
			}
			translation_pages++;

			const PPA_type ppa = (PPA_type)mppn;
			if (ppa >= total_physical_pages_no) {
				PRINT_ERROR("Preconditioning mapped MVPN " << mvpn << " of stream " << stream_id
					<< " to MPPN " << ppa << ", which is outside the device's " << total_physical_pages_no
					<< " physical pages.")
			}
			NVM::FlashMemory::PhysicalPageAddress address;
			ppaToAddress(ppa, address);

			if (!planeIsPermittedForStream(address)) {
				PRINT_ERROR("Preconditioning mapped MVPN " << mvpn << " of stream " << stream_id
					<< " to MPPN " << ppa << " (channel " << address.ChannelID << ", chip " << address.ChipID
					<< ", die " << address.DieID << ", plane " << address.PlaneID
					<< "), which is outside this stream's permitted channels/chips/dies/planes.")
			}

			PlaneBookKeepingType* owning_plane = block_manager->GetPlaneBookkeepingEntry(address);
			BlockPoolSlotType& owning_block = owning_plane->Blocks[address.BlockID];
			if (owning_block.Stream_id != stream_id) {
				PRINT_ERROR("Preconditioning mapped MVPN " << mvpn << " of stream " << stream_id
					<< " to MPPN " << ppa << " in block " << address.BlockID
					<< ", but that block's own bookkeeping records it as owned by stream "
					<< owning_block.Stream_id << " instead.")
			}
			if (!owning_block.Holds_mapping_data) {
				PRINT_ERROR("Preconditioning mapped MVPN " << mvpn << " of stream " << stream_id
					<< " to MPPN " << ppa << ", but that page's owning block is NOT marked as holding "
					<< "translation data.")
			}

			if (!seen_translation_ppas.insert(ppa).second) {
				PRINT_ERROR("Preconditioning mapped more than one MVPN of stream " << stream_id
					<< " to physical page " << ppa << ". Two translation pages cannot share one current physical page.")
			}

			LPA_type recorded_mvpn_as_lpa = NO_LPA;
			flash_controller->ReadMemoryStatusPreconditioning(&address, &recorded_mvpn_as_lpa);
			if ((MVPN_type)recorded_mvpn_as_lpa != mvpn) {
				PRINT_ERROR("Physical page " << ppa << " is mapped from MVPN " << mvpn << " of stream "
					<< stream_id << " but its own metadata names MVPN " << recorded_mvpn_as_lpa << ".")
			}
		}

		/* The replacement for the old plane-wide aggregate: walk this stream's own
		 * blocks (ownership tag, not plane membership alone) across every plane its
		 * domain touches, and cross-check every valid page found that way against
		 * the PPA sets the two forward loops above already built independently from
		 * the mapping table and translation directory. A block's Stream_id/
		 * Holds_mapping_data tags are the SEARCH key, not the proof: a valid page
		 * found on a block tagged for this stream that is not in the corresponding
		 * forward-verified set is exactly the orphaned-page/inconsistent-metadata
		 * case this invariant exists to catch, and it still fails here. User-data
		 * and translation pages are counted separately throughout, never pooled
		 * into one combined total, and no block or page is visited more than once
		 * (the outer loop iterates each (channel,chip,die,plane,block) exactly once;
		 * IsPageValid is queried once per (block, page) pair within it). */
		PPA_type owned_user_data_pages = 0;
		PPA_type owned_translation_pages = 0;
		NVM::FlashMemory::PhysicalPageAddress plane_address;
		for (unsigned int channel_cntr = 0; channel_cntr < domain->Channel_no; channel_cntr++) {
			for (unsigned int chip_cntr = 0; chip_cntr < domain->Chip_no; chip_cntr++) {
				for (unsigned int die_cntr = 0; die_cntr < domain->Die_no; die_cntr++) {
					for (unsigned int plane_cntr = 0; plane_cntr < domain->Plane_no; plane_cntr++) {
						plane_address.ChannelID = domain->Channel_ids[channel_cntr];
						plane_address.ChipID = domain->Chip_ids[chip_cntr];
						plane_address.DieID = domain->Die_ids[die_cntr];
						plane_address.PlaneID = domain->Plane_ids[plane_cntr];
						PlaneBookKeepingType* pbke = block_manager->GetPlaneBookkeepingEntry(plane_address);

						for (unsigned int block_id = 0; block_id < _blocksPerPlane; block_id++) {
							BlockPoolSlotType& block = pbke->Blocks[block_id];
							if (block.Stream_id != stream_id) {
								continue;
							}

							NVM::FlashMemory::PhysicalPageAddress page_address = plane_address;
							page_address.BlockID = (flash_block_ID_type)block_id;
							for (flash_page_ID_type page_id = 0; page_id < block.Current_page_write_index; page_id++) {
								if (!block_manager->IsPageValid(&block, page_id)) {
									continue;
								}
								page_address.PageID = page_id;
								const PPA_type this_ppa = addressToPpa(page_address);

								if (block.Holds_mapping_data) {
									if (seen_translation_ppas.find(this_ppa) == seen_translation_ppas.end()) {
										PRINT_ERROR("Stream " << stream_id << "'s own block " << block_id
											<< " (channel " << plane_address.ChannelID << ", chip " << plane_address.ChipID
											<< ", die " << plane_address.DieID << ", plane " << plane_address.PlaneID
											<< ") holds a valid translation page at PPA " << this_ppa
											<< " that the translation directory does not account for -- an orphaned valid page.")
									}
									owned_translation_pages++;
								} else {
									if (seen_ppas.find(this_ppa) == seen_ppas.end()) {
										PRINT_ERROR("Stream " << stream_id << "'s own block " << block_id
											<< " (channel " << plane_address.ChannelID << ", chip " << plane_address.ChipID
											<< ", die " << plane_address.DieID << ", plane " << plane_address.PlaneID
											<< ") holds a valid user-data page at PPA " << this_ppa
											<< " that no LPA in the mapping table points to -- an orphaned valid page.")
									}
									owned_user_data_pages++;
								}
							}
						}
					}
				}
			}
		}

		if (owned_user_data_pages != (PPA_type)mapped_pages) {
			PRINT_ERROR("Stream " << stream_id << " owns " << owned_user_data_pages
				<< " valid user-data pages by block ownership, but the mapping table accounts for only "
				<< mapped_pages << ".")
		}
		if (owned_translation_pages != translation_pages) {
			PRINT_ERROR("Stream " << stream_id << " owns " << owned_translation_pages
				<< " valid translation pages by block ownership, but the translation directory accounts for only "
				<< translation_pages << ".")
		}

		return (PPA_type)mapped_pages;
	}

	void AddressMappingUnitPageLevel::AllocateAddressPreconditioning(const stream_id_type stream_id, std::map<LPA_type, page_status_type>& lpa_list, std::vector<double>& steady_state_distribution, const FDPPlacementIdentifierType& placement, int preconditioning_seed)
	{
		std::vector<LPA_type>**** assigned_lpas = new std::vector<LPA_type>***[_channelCount];
		for (unsigned int channel_cntr = 0; channel_cntr < _channelCount; channel_cntr++) {
			assigned_lpas[channel_cntr] = new std::vector<LPA_type>**[_chipsPerChannel];
			for (unsigned int chip_cntr = 0; chip_cntr < _chipsPerChannel; chip_cntr++) {
				assigned_lpas[channel_cntr][chip_cntr] = new std::vector<LPA_type>*[_diesPerChip];
				for (unsigned int die_cntr = 0; die_cntr < _diesPerChip; die_cntr++) {
					assigned_lpas[channel_cntr][chip_cntr][die_cntr] = new std::vector<LPA_type>[_planesPerDie];
				}
			}
		}

		//First: distribute LPAs to planes
		NVM::FlashMemory::PhysicalPageAddress plane_address;
		for (auto lpa = lpa_list.begin(); lpa != lpa_list.end();) {
			if ((*lpa).first >= domains[stream_id]->availableLogicalPageNo) {
				PRINT_ERROR("Out of range LPA specified for preconditioning! LPA shoud be smaller than " << domains[stream_id]->availableLogicalPageNo << ", but it is " << (*lpa).first)
			}
			PPA_type ppa = domains[stream_id]->GetPpaForPreconditioning(stream_id, (*lpa).first);
			if (ppa != NO_LPA) {
				PRINT_ERROR("Calling address allocation for a previously allocated LPA during preconditioning!")
			}
			allocatePlaneForPreconditioning(stream_id, (*lpa).first, plane_address);
			if (LPA_type(address_partition_.GetShareOfPhyscialPagesInPlane(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID) * page_no_per_plane)
				> assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()) {
				assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].push_back((*lpa).first);
				lpa++;
			} else {
				lpa_list.erase(lpa++);
			}
		}

		//Second: distribute LPAs within planes based on the steady-state status of blocks
		for (unsigned int channel_cntr = 0; channel_cntr < domains[stream_id]->Channel_no; channel_cntr++) {
			for (unsigned int chip_cntr = 0; chip_cntr < domains[stream_id]->Chip_no; chip_cntr++) {
				for (unsigned int die_cntr = 0; die_cntr < domains[stream_id]->Die_no; die_cntr++) {
					for (unsigned int plane_cntr = 0; plane_cntr < domains[stream_id]->Plane_no; plane_cntr++) {
						plane_address.ChannelID = domains[stream_id]->Channel_ids[channel_cntr];
						plane_address.ChipID = domains[stream_id]->Chip_ids[chip_cntr];
						plane_address.DieID = domains[stream_id]->Die_ids[die_cntr];
						plane_address.PlaneID = domains[stream_id]->Plane_ids[plane_cntr];

						const unsigned int lpas_placed_in_plane = (unsigned int)assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size();

						//Adjust the average
						double model_average = 0;
						std::vector<double> adjusted_steady_state_distribution;
						//Check if probability distribution is correct 
						for (unsigned int i = 0; i <= _pagesPerBlock; i++) {
							model_average += steady_state_distribution[i] * double(i) / double(_pagesPerBlock);
							adjusted_steady_state_distribution.push_back(steady_state_distribution[i]);
						}

						/* N-18.  The number of blocks consumed is derived from the logical
						 * pages actually placed in this plane, not from the plane's geometry.
						 *
						 * It used to be
						 *     (_blocksPerPlane - free_block_reserve / 2) * plane_share
						 * which depends only on how big the plane is and on the GC threshold.
						 * Every plane therefore consumed nearly its whole block pool no matter
						 * how much data was being preconditioned, and at 0% occupancy it took
						 * those blocks to hold nothing at all -- the run died with "Requesting
						 * a free block from an empty pool!" at every occupancy that reached
						 * this far.
						 *
						 * The steady-state model says a block holds `model_average` of its
						 * pages valid, the rest being invalidated garbage.  So holding
						 * `lpas_placed_in_plane` valid pages at that density needs
						 *     ceil(valid / (model_average * pagesPerBlock))
						 * blocks, and zero valid pages need zero blocks.  Rounding up is the
						 * block-allocation granularity requirement: a partially filled block
						 * is allowed in the initial state, a partially allocated one is not.
						 *
						 * Units, explicitly: lpas_placed_in_plane and _pagesPerBlock are PAGE
						 * counts; _blocksPerPlane and free_blocks_reserved_for_gc are BLOCK
						 * counts.  The two are only ever combined through _pagesPerBlock. */
						/* What is actually free right now, not what the geometry suggests.
						 * The plane's block pool has already lost blocks to the mapping
						 * pages StoreMappingTableOnFlashAtStart wrote, and every block this
						 * function consumes is followed by taking one more for the write
						 * frontier.  Deriving the figure from _blocksPerPlane ignored both,
						 * so a goal that looked affordable emptied the pool anyway. */
						const unsigned int free_blocks_reserved_for_gc = _ftl->GC_and_WL_Unit->GetMinimumNumberOfFreeBlocksBeforeGC();
						const double plane_share = address_partition_.GetShareOfPhyscialPagesInPlane(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID);
						const unsigned int free_blocks_in_pool = block_manager->GetPoolSize(plane_address);
						const unsigned int blocks_spoken_for = free_blocks_reserved_for_gc + 1;//+1: the next write frontier
						const unsigned int blocks_available_in_plane = (unsigned int)(double(free_blocks_in_pool > blocks_spoken_for
							? free_blocks_in_pool - blocks_spoken_for : 0u) * plane_share);

						unsigned int physical_block_consumption_goal = 0;
						if (lpas_placed_in_plane > 0) {
							/* DEFENCE IN DEPTH, not the repair.  N-42 was a diverging solver
							 * upstream; it is fixed in Utils::Euler_estimation, which now
							 * refuses to return a non-finite distribution at all.  This
							 * check exists so that no future non-finite value can reach the
							 * integer conversion below, where it would be undefined
							 * behaviour rather than an error.
							 *
							 * `model_average <= 0.0` alone could not do that: every
							 * comparison with NaN is false, so a NaN passed straight
							 * through the old guard.  isfinite is tested first and
							 * separately for that reason.
							 *
							 * If this fires on a supported configuration it means the
							 * solver contract has been broken again -- treat it as a
							 * defect, not as expected behaviour. */
							if (!std::isfinite(model_average)) {
								PRINT_ERROR("The steady-state block-status distribution has a non-finite mean ("
									<< model_average << "), so the number of blocks needed to hold "
									<< lpas_placed_in_plane << " valid pages cannot be computed. The solver must "
									<< "never return a non-finite distribution; this is a defect, not a "
									<< "configuration error.")
							}
							if (model_average <= 0.0) {
								PRINT_ERROR("The steady-state block-status distribution has a zero mean, so the number of blocks needed to hold "
									<< lpas_placed_in_plane << " valid pages is undefined.")
							}

							/* Two different questions, and only one of them is a failure.
							 *
							 * CAN THE DATA FIT AT ALL?  Even packed with no invalid pages,
							 * `lpas_placed_in_plane` valid pages need
							 * ceil(valid / pagesPerBlock) blocks.  If the plane does not have
							 * that many once the garbage-collection reserve is set aside, the
							 * requested occupancy is genuinely impossible on this geometry and
							 * the run must say so.  This is the 100%-occupancy case at low
							 * overprovisioning: logical occupancy and physical free space are
							 * different quantities, and the device can only be fully occupied
							 * logically if the physical room exists for it.
							 *
							 * HOW DENSELY SHOULD IT SIT?  The steady-state model says a block
							 * holds `model_average` of its pages valid, so the initial state
							 * should occupy ceil(valid / (model_average * pagesPerBlock))
							 * blocks.  That figure and the available-block figure are equal in
							 * the ideal -- rho already divides out the reserve -- so rounding
							 * up tips it one block over at every occupancy.  Capping it is not
							 * a reduction of occupancy: every selected LPA is still placed and
							 * still mapped.  Only the modelled invalid-page density moves, and
							 * the distribution is re-centred on the real average below to keep
							 * the block-status histogram consistent with it. */
							const unsigned int minimum_blocks_to_hold_data =
								(lpas_placed_in_plane + _pagesPerBlock - 1) / _pagesPerBlock;
							if (minimum_blocks_to_hold_data > blocks_available_in_plane) {
								PRINT_ERROR("Preconditioning cannot place " << lpas_placed_in_plane
									<< " valid pages in plane (" << plane_address.ChannelID << "," << plane_address.ChipID << ","
									<< plane_address.DieID << "," << plane_address.PlaneID << "): they need at least "
									<< minimum_blocks_to_hold_data << " blocks even fully packed, but only "
									<< blocks_available_in_plane << " of the pool's " << free_blocks_in_pool
									<< " free blocks are available once " << free_blocks_reserved_for_gc
									<< " are reserved for garbage collection and one for the write frontier. "
									<< "The requested initial occupancy does not fit in the physical space this geometry leaves. "
									<< "Reduce Initial_Occupancy_Percentage or increase Overprovisioning_Ratio; silently "
									<< "lowering the requested occupancy is not allowed.")
							}

							const double valid_pages_per_block = model_average * double(_pagesPerBlock);
							if (!std::isfinite(valid_pages_per_block) || valid_pages_per_block <= 0.0) {
								PRINT_ERROR("The modelled valid pages per block is " << valid_pages_per_block
									<< ", which cannot be divided into " << lpas_placed_in_plane
									<< " valid pages. This is a defect in the steady-state solver contract.")
							}
							const double blocks_needed = std::ceil(double(lpas_placed_in_plane) / valid_pages_per_block);
							if (!std::isfinite(blocks_needed) || blocks_needed < 0.0
								|| blocks_needed > double(std::numeric_limits<unsigned int>::max())) {
								PRINT_ERROR("The modelled block requirement " << blocks_needed
									<< " is not representable, so it cannot be converted to a block count.")
							}
							physical_block_consumption_goal = (unsigned int)blocks_needed;
							if (physical_block_consumption_goal > blocks_available_in_plane) {
								physical_block_consumption_goal = blocks_available_in_plane;
							}
							if (physical_block_consumption_goal < minimum_blocks_to_hold_data) {
								physical_block_consumption_goal = minimum_blocks_to_hold_data;
							}
						}

						double real_average = physical_block_consumption_goal == 0
							? model_average
							: double(lpas_placed_in_plane) / (double(physical_block_consumption_goal) * double(_pagesPerBlock));
						if (std::abs(model_average - real_average) * _pagesPerBlock > 0.9999) {
							int displacement_index = int((real_average - model_average) * _pagesPerBlock);
							if (displacement_index > 0) {
								for (int i = 0; i < displacement_index; i++) {
									adjusted_steady_state_distribution[i] = 0;
								}
								for (int i = displacement_index; i < int(_pagesPerBlock); i++) {
									adjusted_steady_state_distribution[i] = steady_state_distribution[i - displacement_index];
								}
							} else {
								displacement_index *= -1;
								for (int i = 0; i < int(_pagesPerBlock) - displacement_index; i++) {
									adjusted_steady_state_distribution[i] = steady_state_distribution[i + displacement_index];
								}
								for (int i = int(_pagesPerBlock) - displacement_index; i < int(_pagesPerBlock); i++) {
									adjusted_steady_state_distribution[i] = 0;
								}
							}
						}
                        const unsigned int total_valid_pages = lpas_placed_in_plane;
                        // block_num_with_x_valid_pages[i] refers to block number with i valid pages
                        std::vector<int> block_num_with_x_valid_pages(_pagesPerBlock + 1, 0);
                        // ======================
                        // 1) Sample
                        //  we sample physical_block_consumption_goal times based on adjusted_steady_state_distribution
                        // ======================
                        /* N-16.  This was `static thread_local std::mt19937_64
                         * rng(std::random_device{}())`, so the same configuration built a
                         * different device on every run and no golden output over a
                         * preconditioned run could ever be recorded.  The generator is now
                         * seeded from the configured preconditioning seed and is local to
                         * the call, so it also cannot carry state between streams or
                         * between devices in one process. */
                        std::mt19937_64 rng((std::mt19937_64::result_type)preconditioning_seed);
                        std::discrete_distribution<int> dist(
                                adjusted_steady_state_distribution.begin(),
                                adjusted_steady_state_distribution.end()
                        );
                        for (unsigned int i = 0; i < physical_block_consumption_goal; ++i)
                            block_num_with_x_valid_pages[dist(rng)]++;

                        // ======================
                        // 3) Satisfy valid pages number constrain
                        // ======================
                        long long cur_valid_pages = 0;
                        for (unsigned int i = 0; i <= _pagesPerBlock; ++i)
                            cur_valid_pages += 1LL * i * block_num_with_x_valid_pages[i];
                        /* N-16b.  `delta` was unsigned.  The sampler overshoots whenever the
                         * plane holds fewer valid pages than the steady-state distribution
                         * predicts -- the normal case at low occupancy and certain at zero --
                         * and the subtraction then wrapped to roughly 4e9.  The promote loop
                         * below ran to exhaustion, driving every block into the full-valid
                         * bucket, and the demote loop's `delta < 0` guard was unreachable dead
                         * code.  Signed, with enough width for pagesPerBlock * blocksPerPlane,
                         * both directions are live and mean what they say: positive means the
                         * sampled histogram holds too few valid pages, negative too many. */
                        long long delta = (long long)total_valid_pages - cur_valid_pages;
                        // we need more valid pages
                        for (unsigned int i = 0; i < _pagesPerBlock && delta > 0; ++i) {
                            while (block_num_with_x_valid_pages[i] > 0 && delta > 0) {
                                block_num_with_x_valid_pages[i]--;
                                block_num_with_x_valid_pages[i + 1]++;
                                delta--;
                            }
                        }
                        // we have more valid pages than we need
                        for (unsigned int i = _pagesPerBlock; i > 0 && delta < 0; --i) {
                            while (block_num_with_x_valid_pages[i] > 0 && delta < 0) {
                                block_num_with_x_valid_pages[i]--;
                                block_num_with_x_valid_pages[i - 1]++;
                                delta++;
                            }
                        }
						for (int valid_pages_in_block = _pagesPerBlock; valid_pages_in_block >= 0; valid_pages_in_block--) {
							unsigned int block_num = block_num_with_x_valid_pages[valid_pages_in_block];
                            for (unsigned int block_cntr = 0; block_cntr < block_num; block_cntr++) {
								//Assign physical addresses
								std::vector<NVM::FlashMemory::PhysicalPageAddress> addresses;
								/* valid_pages_in_block itself must stay `int` (the
								 * enclosing loop's own `>= 0` condition would never
								 * become false if it were unsigned), but it is
								 * provably non-negative at this exact point -- that
								 * same loop condition already guarantees it -- so
								 * casting it to match .size()'s own type here is a
								 * justified, bounds-checked comparison, not an unsafe
								 * cast to silence a warning. */
								if (assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size() < static_cast<std::size_t>(valid_pages_in_block)) {
									valid_pages_in_block = int(assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size());
								}
								for (int page_cntr = 0; page_cntr < valid_pages_in_block; page_cntr++) {
									NVM::FlashMemory::PhysicalPageAddress addr(plane_address.ChannelID, plane_address.ChipID, plane_address.DieID, plane_address.PlaneID, 0, 0);
									addresses.push_back(addr);
								}
								block_manager->AllocatePagesAndInvalidateRemainingPreconditioning(stream_id, plane_address, addresses, placement);

								//Update mapping table
								for (auto const &address : addresses) {
									LPA_type lpa = assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].back();
									assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].pop_back();
									PPA_type ppa = addressToPpa(address);
									flash_controller->ChangeMemoryStatusPreconditioning(&address, &lpa);

									domains[stream_id]->GlobalMappingTable[lpa].PPA = ppa;
									/* Record the placement the page was actually written under, not
									 * INVALID.  A preconditioned page is indistinguishable from one the
									 * workload wrote, so garbage collection must be able to attribute
									 * it to the same reclaim unit. */
									domains[stream_id]->GlobalMappingTable[lpa].reclaimGroupId = placement.reclaimGroupIdentifier;
									domains[stream_id]->GlobalMappingTable[lpa].reclaimUnitId = placement.placementHandle;
									domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap = (*lpa_list.find(lpa)).second;
									domains[stream_id]->GlobalMappingTable[lpa].TimeStamp = 0;
								}
							}
						}
						if (assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size() > 0) {
							PRINT_ERROR("It is not possible to assign PPA to all LPAs in allocateAddressPreconditioning! It is not safe to continue preconditioning." << assigned_lpas[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size())
						}
					}
				}
			}
		}

		for (unsigned int channel_cntr = 0; channel_cntr < _channelCount; channel_cntr++) {
			for (unsigned int chip_cntr = 0; chip_cntr < _chipsPerChannel; chip_cntr++) {
				for (unsigned int die_cntr = 0; die_cntr < _diesPerChip; die_cntr++) {
					delete[] assigned_lpas[channel_cntr][chip_cntr][die_cntr];
				}
				delete[] assigned_lpas[channel_cntr][chip_cntr];
			}
			delete[] assigned_lpas[channel_cntr];
		}
		delete[] assigned_lpas;
	}

	void AddressMappingUnitPageLevel::AllocateNewPageForGc(NVMTransactionFlashWR* transaction, bool is_translation_page)
	{
		if (is_translation_page) {
			MPPN_type mppn = domains[transaction->Stream_id]->GlobalTranslationDirectory[transaction->LPA].MPPN;
			if (mppn == NO_MPPN) {
				PRINT_ERROR("Unexpected situation occured for gc write in Allocate_new_page_for_gc function!")
			}

			allocatePageInPlaneForTranslationWrite(transaction, (MVPN_type)transaction->LPA, true);
			transaction->physicalAddressDetermined = true;
		} else {
			if (!domains[transaction->Stream_id]->MappingEntryAccessible(_idealMappingTable, transaction->Stream_id, transaction->LPA)) {
				/* N-62.  A reservation is never a victim, so this may find no evictable entry.
				 * Garbage collection cannot wait for one -- it is the path that frees capacity --
				 * so the mapping goes straight to the GMT instead, which is exactly where it would
				 * have ended up had the CMT entry been evicted later. */
				/* N-63.  "Not accessible" covers an ABSENT entry and a RESERVATION alike, and
				 * they need opposite handling.  A reservation must keep its single slot --
				 * reserving a second one for the same LPA throws "Duplicate lpa insertion into
				 * CMT!" -- so this relocation leaves the CMT alone entirely and works through
				 * the GMT, which is authoritative while the fetch is outstanding and is what
				 * the pending arrival will install. */
				bool cmt_slot_obtained = !domains[transaction->Stream_id]->MappingReservationInFlight(_idealMappingTable, transaction->Stream_id, transaction->LPA);
				if (cmt_slot_obtained && !domains[transaction->Stream_id]->CMT->CheckFreeSlotAvailability()) {
					LPA_type evicted_lpa;
					CMTSlotType evictedItem;
					cmt_slot_obtained = domains[transaction->Stream_id]->CMT->EvictOneSlot(evicted_lpa, evictedItem);
					if (cmt_slot_obtained && evictedItem.Dirty) {
						/* In order to eliminate possible race conditions for the requests that
						* will access the evicted lpa in the near future (before the translation
						* write finishes), MQSim updates GMT (the on flash mapping table) right
						* after eviction happens.*/

						domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
						domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
						domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
						domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
						if (domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp) {
							throw std::logic_error("Unexpected situation occurred in handling GMT!");
						}
						domains[transaction->Stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
						generateFlashWritebackRequestForMappingData(transaction->Stream_id, evicted_lpa);
					}
				}
				if (cmt_slot_obtained) {
					domains[transaction->Stream_id]->CMT->ReserveSlotForLpn(transaction->Stream_id, transaction->LPA);
					domains[transaction->Stream_id]->CMT->InsertNewMappingInfo(
						transaction->Stream_id,
						transaction->LPA,
						addressToPpa(transaction->address),
						transaction->write_sectors_bitmap,
						transaction->fdpPlacementIdentifier.reclaimGroupIdentifier,
						transaction->fdpPlacementIdentifier.placementHandle);
				} else {
					domains[transaction->Stream_id]->GlobalMappingTable[transaction->LPA].PPA = addressToPpa(transaction->address);
					domains[transaction->Stream_id]->GlobalMappingTable[transaction->LPA].WrittenStateBitmap = transaction->write_sectors_bitmap;
					domains[transaction->Stream_id]->GlobalMappingTable[transaction->LPA].reclaimGroupId = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
					domains[transaction->Stream_id]->GlobalMappingTable[transaction->LPA].reclaimUnitId = transaction->fdpPlacementIdentifier.placementHandle;
				}
			}

			allocatePageInPlaneForUserWrite(transaction, true);
			transaction->physicalAddressDetermined = true;

			//the mapping entry should be updated
			stream_id_type stream_id = transaction->Stream_id;
			device_stats_.total_CMT_queries++;
			device_stats_.total_CMT_queries_per_stream[stream_id]++;

			//either limited or unlimited mapping
			if (domains[stream_id]->MappingEntryAccessible(_idealMappingTable, stream_id, transaction->LPA)) {
				device_stats_.CMT_hits++;
				device_stats_.CMT_hits_per_stream[stream_id]++;
				device_stats_.total_writeTR_CMT_queries++;
				device_stats_.total_writeTR_CMT_queries_per_stream[stream_id]++;
				device_stats_.writeTR_CMT_hits++;
				device_stats_.writeTR_CMT_hits_per_stream[stream_id]++;
				domains[stream_id]->UpdateMappingInfo(
					_idealMappingTable,
					stream_id,
					transaction->LPA,
					transaction->PPA,
					transaction->write_sectors_bitmap,
					transaction->fdpPlacementIdentifier.reclaimGroupIdentifier,
					transaction->fdpPlacementIdentifier.placementHandle);
			} else { //the else block only executed for non-ideal mapping table in which CMT has a limited capacity and mapping data is read/written from/to the flash storage
				/* N-62.  A reservation is never a victim, so this may find no evictable entry.
				 * Garbage collection cannot wait for one -- it is the path that frees capacity --
				 * so the mapping goes straight to the GMT instead, which is exactly where it would
				 * have ended up had the CMT entry been evicted later. */
				/* N-63.  "Not accessible" covers an ABSENT entry and a RESERVATION alike, and
				 * they need opposite handling.  A reservation must keep its single slot --
				 * reserving a second one for the same LPA throws "Duplicate lpa insertion into
				 * CMT!" -- so this relocation leaves the CMT alone entirely and works through
				 * the GMT, which is authoritative while the fetch is outstanding and is what
				 * the pending arrival will install. */
				bool cmt_slot_obtained = !domains[stream_id]->MappingReservationInFlight(_idealMappingTable, stream_id, transaction->LPA);
				if (cmt_slot_obtained && !domains[stream_id]->CMT->CheckFreeSlotAvailability()) {
					LPA_type evicted_lpa;
					CMTSlotType evictedItem;
					cmt_slot_obtained = domains[stream_id]->CMT->EvictOneSlot(evicted_lpa, evictedItem);
					if (cmt_slot_obtained && evictedItem.Dirty) {
						/* In order to eliminate possible race conditions for the requests that
						* will access the evicted lpa in the near future (before the translation
						* write finishes), MQSim updates GMT (the on flash mapping table) right
						* after eviction happens.*/


						domains[stream_id]->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
						domains[stream_id]->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
						domains[stream_id]->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
						domains[stream_id]->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
						if (domains[stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
							throw std::logic_error("Unexpected situation occurred in handling GMT!");
						domains[stream_id]->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
						generateFlashWritebackRequestForMappingData(stream_id, evicted_lpa);
					}
				}
				if (cmt_slot_obtained) {
					domains[stream_id]->CMT->ReserveSlotForLpn(stream_id, transaction->LPA);
					domains[stream_id]->CMT->InsertNewMappingInfo(
						stream_id,
						transaction->LPA,
						transaction->PPA,
						transaction->write_sectors_bitmap,
						transaction->fdpPlacementIdentifier.reclaimGroupIdentifier,
						transaction->fdpPlacementIdentifier.placementHandle);
				} else {
					domains[stream_id]->GlobalMappingTable[transaction->LPA].PPA = transaction->PPA;
					domains[stream_id]->GlobalMappingTable[transaction->LPA].WrittenStateBitmap = transaction->write_sectors_bitmap;
					domains[stream_id]->GlobalMappingTable[transaction->LPA].reclaimGroupId = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
					domains[stream_id]->GlobalMappingTable[transaction->LPA].reclaimUnitId = transaction->fdpPlacementIdentifier.placementHandle;
				}
			}
		}
	}

	void AddressMappingUnitPageLevel::allocatePlaneForPreconditioning(stream_id_type stream_id, LPA_type lpn, NVM::FlashMemory::PhysicalPageAddress& targetAddress)
	{
		AddressMappingDomain* domain = domains[stream_id];

		switch (domain->PlaneAllocationScheme) {
			case Flash_Plane_Allocation_Scheme_Type::CWDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}
	}

	void AddressMappingUnitPageLevel::allocatePlaneForUserWrite(NVMTransactionFlashWR* transaction)
	{
		LPA_type lpn = transaction->LPA;
		NVM::FlashMemory::PhysicalPageAddress& targetAddress = transaction->address;
		AddressMappingDomain* domain = domains[transaction->Stream_id];

		switch (domain->PlaneAllocationScheme) {
			case Flash_Plane_Allocation_Scheme_Type::CWDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)(lpn % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)(lpn % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Die_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Die_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)(lpn % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)((lpn / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				targetAddress.ChannelID = domain->Channel_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				targetAddress.ChipID = domain->Chip_ids[(unsigned int)((lpn / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				targetAddress.DieID = domain->Die_ids[(unsigned int)((lpn / domain->Plane_no) % domain->Die_no)];
				targetAddress.PlaneID = domain->Plane_ids[(unsigned int)(lpn % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}
	}

	void AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite(NVMTransactionFlashWR* transaction, bool is_for_gc)
	{
		/* B2b no-hint FDP.  The single, earliest safe placement-resolution point:
		 * before the LPA-barrier assertion below, before GetPpa/invalidation,
		 * before the pSLC/native dispatch that reaches frontier indexing. A
		 * malformed explicit hint is rejected here, before this transaction has
		 * caused any storage-metadata mutation. Foreground only -- GC relocation
		 * (is_for_gc==true) never reaches this call, by this same guard; GC
		 * never carries a host hint to resolve in the first place. No-op for
		 * any block manager without a RUH concept (FlashBlockManagerBase's own
		 * default), so conventional and ZNS behavior is unchanged by
		 * construction. */
		if (!is_for_gc) {
			block_manager->ResolveForegroundPlacementIdentifier(transaction);
		}

		/* A foreground write must never reach page allocation while garbage collection holds the
		 * barrier for its LPA: allocating here commits a new mapping, and GC is still reading the
		 * old page on the strength of the mapping it verified when it took the barrier.  Every
		 * path that dispatches a user write is supposed to test isLpaLockedForGc first and park
		 * the write behind the LPA; this states that obligation where it can actually be enforced,
		 * rather than trusting each caller to remember.  GC's own relocation write is the barrier
		 * holder, so it is exempt.
		 *
		 * StartServicingWritesForOverfullPlane used to reach here with the barrier held -- the
		 * defect this assertion pins. */
		if (!is_for_gc && isLpaLockedForGc(transaction->Stream_id, transaction->LPA)) {
			PRINT_ERROR("A foreground write reached page allocation for stream " << transaction->Stream_id
				<< " LPA " << transaction->LPA << " while that LPA is held by a garbage-collection barrier. "
				<< "Allocating now would supersede the mapping GC is relocating from.")
		}
		AddressMappingDomain* domain = domains[transaction->Stream_id];
		PPA_type old_ppa = domain->GetPpa(_idealMappingTable, transaction->Stream_id, transaction->LPA);
		NVM::FlashMemory::PhysicalPageAddress oldAddr;

		if (old_ppa == NO_PPA)  /*this is the first access to the logical page*/
		{
			if (is_for_gc) {
				PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_user_write function for a GC/WL write!")
			}
		} else {
			if (is_for_gc) {
				ppaToAddress(old_ppa, oldAddr);
                block_manager->InvalidatePage(oldAddr);
				page_status_type page_status_in_cmt = domain->GetPageStatus(_idealMappingTable, transaction->Stream_id, transaction->LPA);
				if (page_status_in_cmt != transaction->write_sectors_bitmap)
					PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_user_write for a GC/WL write!")
			} else {
				page_status_type prev_page_status = domain->GetPageStatus(_idealMappingTable, transaction->Stream_id, transaction->LPA);
				page_status_type status_intersection = transaction->write_sectors_bitmap & prev_page_status;
				//check if an update read is required
				if (status_intersection == prev_page_status) {
					ppaToAddress(old_ppa, oldAddr);
                    block_manager->InvalidatePage(oldAddr);
				} else {
					page_status_type read_pages_bitmap = status_intersection ^ prev_page_status;
					NVMTransactionFlashRD *update_read_tr = new NVMTransactionFlashRD(transaction->source, transaction->Stream_id,
						count_sector_no_from_status_bitmap(read_pages_bitmap) * SECTOR_SIZE_IN_BYTE, transaction->LPA, old_ppa, transaction->userIORequest,
						transaction->Content, transaction, read_pages_bitmap, domain->GlobalMappingTable[transaction->LPA].TimeStamp);
					ppaToAddress(old_ppa, update_read_tr->address);
					block_manager->readTransactionIssued(update_read_tr->address);//Inform block manager about a new transaction as soon as the transaction's target address is determined
                    block_manager->InvalidatePage(update_read_tr->address);
					transaction->RelatedRead = update_read_tr;
				}
			}
		}

		/*The following lines should not be ordered with respect to the block_manager->invalidatePage
		* function call in the above code blocks. Otherwise, GC may be invoked (due to the call to Allocate_block_....) and
		* may decide to move a page that is just invalidated.*/
		if (is_for_gc) {
			block_manager->AllocateBlockPageForGcWrite(transaction, oldAddr);
		} else {
			/* M2.4 Checkpoint 3 (Stage B); M2.7 Checkpoint C.  The ENTIRE
			 * foreground pSLC-routing decision: a pure, stateless check of
			 * PslcAdmissionOpen (false whenever pSLC is disabled, this
			 * plane/stream never had a pSLC frontier, or admission has
			 * permanently closed after exhaustion), then either the pSLC
			 * allocator or the UNCHANGED native one -- the direct-bypass
			 * policy falls out of this for free, since "admission closed"
			 * means this same, pre-existing call runs exactly as it did
			 * before. Everything below this point (PPA/mapping update) is
			 * identical regardless of which allocator ran.
			 *
			 * The two extra arguments are polymorphic hooks
			 * (FlashBlockManagerBase.h), not an FDP-specific branch here:
			 * ResolvePslcFrontierIndex() and PslcAllowsLazyFrontierAcquisition()
			 * both default to exactly today's MultiStream/ZNS behavior (flat
			 * stream-id indexing, lazy acquisition disallowed), so this call
			 * is numerically and behaviorally IDENTICAL to the pre-Checkpoint-C
			 * two-argument call for every manager that does not override
			 * them. FlashBlockManagerFDP overrides both, which is what lets
			 * this one, shared call site route an FDP RUH's first write to a
			 * lazily-acquired frontier instead of treating a null
			 * PSLC_Data_wf slot as permanently closed. */
			if (block_manager->PslcAdmissionOpen(transaction->address, transaction->Stream_id,
				block_manager->ResolvePslcFrontierIndex(transaction),
				block_manager->PslcAllowsLazyFrontierAcquisition())) {
				block_manager->AllocateBlockPagePslcUserWrite(transaction);
				device_stats_.Total_pslc_host_writes++;
			} else {
				block_manager->AllocateBlockPageUserWrite(transaction);
				// M2.5 Checkpoint 4 (Stage 9).  Only counted as a "bypass" on a
				// pSLC-enabled device -- on a device where pSLC was never
				// configured at all, every write always takes this branch, and
				// that is ordinary native operation, not a bypass of anything.
				if (block_manager->PslcEnabled()) {
					device_stats_.Total_pslc_native_bypass_writes++;
				}
			}
		}
		transaction->PPA = addressToPpa(transaction->address);
		domain->UpdateMappingInfo(
			_idealMappingTable,
			transaction->Stream_id,
			transaction->LPA,
			transaction->PPA,
			((NVMTransactionFlashWR*)transaction)->write_sectors_bitmap | domain->GetPageStatus(_idealMappingTable, transaction->Stream_id, transaction->LPA),
			transaction->fdpPlacementIdentifier.reclaimGroupIdentifier,
			transaction->fdpPlacementIdentifier.placementHandle);
	}

	void AddressMappingUnitPageLevel::allocatePlaneForTranslationWrite(NVMTransactionFlash* transaction)
	{
		allocatePlaneForUserWrite((NVMTransactionFlashWR*)transaction);
	}

	void AddressMappingUnitPageLevel::allocatePageInPlaneForTranslationWrite(NVMTransactionFlashWR* transaction, MVPN_type mvpn, bool is_for_gc)
	{
		AddressMappingDomain* domain = domains[transaction->Stream_id];

		MPPN_type old_MPPN = domain->GlobalTranslationDirectory[mvpn].MPPN;
		/*this is the first access to the mvpn*/
		if (old_MPPN == NO_MPPN) {
			if (is_for_gc) {
				PRINT_ERROR("Unexpected mapping table status in allocate_page_in_plane_for_translation_write for a GC/WL write!")
			}
		} else {
			NVM::FlashMemory::PhysicalPageAddress prevAddr;
			ppaToAddress(old_MPPN, prevAddr);
			block_manager->InvalidatePage(prevAddr);
		}

		block_manager->AllocateBlockPageForAddrTranslationWrite(transaction, false);
		transaction->PPA = addressToPpa(transaction->address);
		domain->GlobalTranslationDirectory[mvpn].MPPN = (MPPN_type)transaction->PPA;
		domain->GlobalTranslationDirectory[mvpn].reclaimGroupId = transaction->fdpPlacementIdentifier.reclaimGroupIdentifier;
		domain->GlobalTranslationDirectory[mvpn].reclaimUnitId = transaction->fdpPlacementIdentifier.placementHandle;
		domain->GlobalTranslationDirectory[mvpn].TimeStamp = CurrentTimeStamp;
	}

	PPA_type AddressMappingUnitPageLevel::onlineCreateEntryForReads(NVMTransactionFlashRD* readTransaction)
	{
		auto lpa = readTransaction->LPA;
		/* N-54.  A REFERENCE, so the plane-allocation scheme below resolves this
		 * read's channel, chip, die and plane into the transaction's own address --
		 * which is what `AllocateBlockPageForNonexistingUserRead` then reads to pick
		 * the plane, and what it publishes the allocated block and page back into.
		 * One address object therefore carries the whole handoff: resolved topology
		 * in, allocated page out, and the mapping, the metadata stamp and the
		 * program-count reservation below all name that same physical page.
		 *
		 * It used to be a copy.  The manager saw a zero-initialised address and so
		 * allocated every synthetic page in channel 0 / chip 0 / die 0 / plane 0,
		 * and the mapping was then built from this stale copy -- block 0, page 0 of
		 * the resolved plane -- so hundreds of simultaneously live LPAs aliased one
		 * physical page while the pages actually consumed were mapped by nobody.
		 * `allocatePlaneForUserWrite` has always bound this by reference. */
		auto& read_address = readTransaction->address;
		auto stream_id = readTransaction->Stream_id;
		AddressMappingDomain* domain = domains[stream_id];

		switch (domain->PlaneAllocationScheme) {
			//Static: Channel first
			case Flash_Plane_Allocation_Scheme_Type::CWDP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CWPD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDWP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CDPW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPWD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::CPDW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)(lpa % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Channel_no) % domain->Plane_no)];
				break;
				//Static: Way first
			case Flash_Plane_Allocation_Scheme_Type::WCDP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WCPD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDCP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WDPC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Die_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPCD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::WPDC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)(lpa % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Chip_no * domain->Plane_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Chip_no) % domain->Plane_no)];
				break;
				//Static: Die first
			case Flash_Plane_Allocation_Scheme_Type::DCWP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Die_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DCPW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Die_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWCP:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Die_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Die_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no * domain->Channel_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DWPC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Die_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / (domain->Die_no * domain->Chip_no)) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPCW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Die_no) % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::DPWC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Die_no * domain->Plane_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)(lpa % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)((lpa / domain->Die_no) % domain->Plane_no)];
				break;
				//Static: Plane first
			case Flash_Plane_Allocation_Scheme_Type::PCWD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PCDW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWCD:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no * domain->Channel_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PWDC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Chip_no)) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDCW:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no * domain->Channel_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			case Flash_Plane_Allocation_Scheme_Type::PDWC:
				read_address.ChannelID = domain->Channel_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no * domain->Chip_no)) % domain->Channel_no)];
				read_address.ChipID = domain->Chip_ids[(unsigned int)((lpa / (domain->Plane_no * domain->Die_no)) % domain->Chip_no)];
				read_address.DieID = domain->Die_ids[(unsigned int)((lpa / domain->Plane_no) % domain->Die_no)];
				read_address.PlaneID = domain->Plane_ids[(unsigned int)(lpa % domain->Plane_no)];
				break;
			default:
				PRINT_ERROR("Unknown plane allocation scheme type!")
		}

		/* N-61 -- SYNTHETIC-READ FREE-BLOCK CREDIT GATE (#1R).
		 *
		 * Everything above is pure address arithmetic into this transaction's OWN
		 * address, so it is idempotent and nothing global has moved.  This is therefore
		 * the last point at which the read is fully retryable: no block has left
		 * `Free_block_pool`, no GMT or CMT entry has been published, no CMT entry has
		 * been dirtied, no program reservation has been taken, no page counter has
		 * moved, and the transaction has no PPA.
		 *
		 * Materialization is NOT restricted.  A synthetic read still takes any page the
		 * data frontier has left, whatever the free-block pressure, because spending a
		 * page the frontier already owns cannot reduce the free-BLOCK pool.  Only the
		 * read that would roll the frontier into a NEW block is gated, and it is gated
		 * on the credit rule: with F free blocks and K admitted GC episodes the exact
		 * remaining GC demand D satisfies D <= K, so taking one block is safe exactly
		 * when F > K.
		 *
		 * An earlier revision gated this on `StopServicingWrites` instead.  That
		 * compares the pool against the CONFIGURED concurrency maximum rather than the
		 * episodes actually admitted, so it deferred reads whenever the pool was low
		 * even with no GC running -- which conserved blocks, starved the frontier
		 * rollovers that trigger `CheckGcRequired`, and left the capacity write queue
		 * without the erase completions that are its only drain event.  Measured on the
		 * two pressure cells it stalled them at 7673/8000 and 4393/8000; the credit
		 * rule does not. */
		if (block_manager->NonexistingUserReadWouldConsumeFreeBlock(readTransaction)
			&& !block_manager->NonGcAllocationHasFreeBlockCredit(read_address)) {
			return NO_PPA;
		}

		block_manager->AllocateBlockPageForNonexistingUserRead(readTransaction);
		PPA_type ppa = addressToPpa(read_address);
		domain->UpdateMappingInfo(_idealMappingTable, stream_id, lpa, ppa, readTransaction->read_sectors_bitmap, FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);


		block_manager->ProgramTransactionServiced(readTransaction->address);
		flash_controller->ChangeFlashPageStatusForPreconditioning(readTransaction->address, readTransaction->LPA);

		return ppa;
	}

	inline void AddressMappingUnitPageLevel::GetDataMappingInfoForGc(const stream_id_type stream_id, const LPA_type lpa, PPA_type& ppa, page_status_type& page_state)
	{
		if (domains[stream_id]->MappingEntryAccessible(_idealMappingTable, stream_id, lpa)) {
			ppa = domains[stream_id]->GetPpa(_idealMappingTable, stream_id, lpa);
			page_state = domains[stream_id]->GetPageStatus(_idealMappingTable, stream_id, lpa);
		} else {
			ppa = domains[stream_id]->GlobalMappingTable[lpa].PPA;
			page_state = domains[stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap;
		}
	}

	inline void AddressMappingUnitPageLevel::GetTranslationMappingInfoForGc(const stream_id_type stream_id, const MVPN_type mvpn, MPPN_type& mppa, sim_time_type& timestamp)
	{
		mppa = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
		timestamp = domains[stream_id]->GlobalTranslationDirectory[mvpn].TimeStamp;
	}

	inline MVPN_type AddressMappingUnitPageLevel::getMVPN(const LPA_type lpn, stream_id_type)
	{
		//return (MVPN_type)((lpn % (domains[stream_id]->availableLogicalPageNo)) / no_of_translation_entries_per_page);
		return (MVPN_type)(lpn / no_of_translation_entries_per_page);
	}

	inline LPA_type AddressMappingUnitPageLevel::getStartLPNInMVP(const MVPN_type mvpn)
	{
		return (MVPN_type)(mvpn * no_of_translation_entries_per_page);
	}

	inline LPA_type AddressMappingUnitPageLevel::getEndLPNInMVP(const MVPN_type mvpn)
	{
		return (MVPN_type)(mvpn * no_of_translation_entries_per_page + no_of_translation_entries_per_page - 1);
	}

	LPA_type AddressMappingUnitPageLevel::GetAvailableLogicalPageNo(stream_id_type stream_id)
	{
		return this->domains[stream_id]->availableLogicalPageNo;
	}

	MappingEntryRequestResult AddressMappingUnitPageLevel::requestMappingEntry(const stream_id_type stream_id, const LPA_type lpa)
	{
		AddressMappingDomain* domain = domains[stream_id];
		MVPN_type mvpn = getMVPN(lpa, stream_id);

		/*This is the first time that a user request accesses this address.
		Just create an entry in cache! No flash read is needed.*/
		if (domain->GlobalTranslationDirectory[mvpn].MPPN == NO_MPPN) {
			if (!domain->CMT->CheckFreeSlotAvailability()) {
				LPA_type evicted_lpa;
				CMTSlotType evictedItem;
				/* N-62.  Nothing has been reserved, recorded or issued for this LPA yet, so
				 * returning here leaves no partial state behind. */
				if (!domain->CMT->EvictOneSlot(evicted_lpa, evictedItem)) {
					return MappingEntryRequestResult::NO_EVICTABLE_CMT_SLOT;
				}
				if (evictedItem.Dirty) {
					/* In order to eliminate possible race conditions for the requests that
					* will access the evicted lpa in the near future (before the translation
					* write finishes), MQSim updates GMT (the on flash mapping table) right
					* after eviction happens.*/				
					domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
					domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
					domain->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
					domain->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
					if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
						throw std::logic_error("Unexpected situation occurred in handling GMT!");
					domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
					generateFlashWritebackRequestForMappingData(stream_id, evicted_lpa);
				}
			}
			domain->CMT->ReserveSlotForLpn(stream_id, lpa);
			domain->CMT->InsertNewMappingInfo(stream_id, lpa, NO_PPA, UNWRITTEN_LOGICAL_PAGE, FDPPlacementIdentifierType::INVALID_VALUE, FDPPlacementIdentifierType::INVALID_VALUE);
			
			return MappingEntryRequestResult::MAPPING_ACCESSIBLE;
		}

		/*A read transaction is already under process to retrieve the MVP content.
		* This situation may happen in two different cases:
		* 1. A read has been issued to retrieve unchanged parts of the mapping data and merge them
		*     with the changed parts (i.e., an update read of MVP). This read will be followed
		*     by a writeback of MVP content to a new flash page.
		* 2. A read has been issued to retrieve the mapping data for some previous user requests*/
		if (domain->ArrivingMappingEntries.find(mvpn) != domain->ArrivingMappingEntries.end())
		{
			if (domain->CMT->IsSlotReservedForLpnAndWaiting(stream_id, lpa)) {
				return MappingEntryRequestResult::FETCH_IN_FLIGHT;
			} else { //An entry should be created in the cache
				if (!domain->CMT->CheckFreeSlotAvailability()) {
					LPA_type evicted_lpa;
					CMTSlotType evictedItem;
					/* N-62.  Nothing has been reserved, recorded or issued for this LPA yet, so
					 * returning here leaves no partial state behind. */
					if (!domain->CMT->EvictOneSlot(evicted_lpa, evictedItem)) {
						return MappingEntryRequestResult::NO_EVICTABLE_CMT_SLOT;
					}
					if (evictedItem.Dirty) {
						/* In order to eliminate possible race conditions for the requests that
						* will access the evicted lpa in the near future (before the translation
						* write finishes), MQSim updates GMT (the on flash mapping table) right
						* after eviction happens.*/
						domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
						domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
						domain->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
						domain->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
						if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
							throw std::logic_error("Unexpected situation occured in handling GMT!");
						domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
						generateFlashWritebackRequestForMappingData(stream_id, evicted_lpa);
					}
				}
				domain->CMT->ReserveSlotForLpn(stream_id, lpa);
				domain->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpa));

				return MappingEntryRequestResult::FETCH_IN_FLIGHT;
			}
		}

		/*MQSim assumes that the data of all departing (evicted from CMT) translation pages are in memory, until
		the flash program operation finishes and the entry it is cleared from DepartingMappingEntries.*/
		if (domain->DepartingMappingEntries.find(mvpn) != domain->DepartingMappingEntries.end()) {
			if (!domain->CMT->CheckFreeSlotAvailability()) {
				LPA_type evicted_lpa;
				CMTSlotType evictedItem;
				/* N-62.  Nothing has been reserved, recorded or issued for this LPA yet, so
				 * returning here leaves no partial state behind. */
				if (!domain->CMT->EvictOneSlot(evicted_lpa, evictedItem)) {
					return MappingEntryRequestResult::NO_EVICTABLE_CMT_SLOT;
				}
				if (evictedItem.Dirty) {
					/* In order to eliminate possible race conditions for the requests that
					* will access the evicted lpa in the near future (before the translation
					* write finishes), MQSim updates GMT (the on flash mapping table) right
					* after eviction happens.*/
					domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
					domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
					domain->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
					domain->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
					if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp)
						throw std::logic_error("Unexpected situation occured in handling GMT!");
					domain->GlobalMappingTable[lpa].TimeStamp = CurrentTimeStamp;
					generateFlashWritebackRequestForMappingData(stream_id, evicted_lpa);
				}
			}
			domain->CMT->ReserveSlotForLpn(stream_id, lpa);
			/*Hack: since we do not actually save the values of translation requests, we copy the mapping
			data from GlobalMappingTable (which actually must be stored on flash)*/
			domain->CMT->InsertNewMappingInfo(
				stream_id,
				lpa,
				domain->GlobalMappingTable[lpa].PPA,
				domain->GlobalMappingTable[lpa].WrittenStateBitmap,
				domain->GlobalMappingTable[lpa].reclaimGroupId,
				domain->GlobalMappingTable[lpa].reclaimUnitId);
			
			return MappingEntryRequestResult::MAPPING_ACCESSIBLE;
		}

		//Non of the above options provide mapping data. So, MQSim, must read the translation data from flash memory
		if (!domain->CMT->CheckFreeSlotAvailability()) {
			LPA_type evicted_lpa;
			CMTSlotType evictedItem;
			/* N-62.  Nothing has been reserved, recorded or issued for this LPA yet, so
			 * returning here leaves no partial state behind. */
			if (!domain->CMT->EvictOneSlot(evicted_lpa, evictedItem)) {
				return MappingEntryRequestResult::NO_EVICTABLE_CMT_SLOT;
			}
			if (evictedItem.Dirty) {
				/* In order to eliminate possible race conditions for the requests that
				* will access the evicted lpa in the near future (before the translation
				* write finishes), MQSim updates GMT (the on flash mapping table) right
				* after eviction happens.*/
				domain->GlobalMappingTable[evicted_lpa].PPA = evictedItem.PPA;
				domain->GlobalMappingTable[evicted_lpa].WrittenStateBitmap = evictedItem.WrittenStateBitmap;
				domain->GlobalMappingTable[evicted_lpa].reclaimGroupId = evictedItem.reclaimGroupId;
				domain->GlobalMappingTable[evicted_lpa].reclaimUnitId = evictedItem.reclaimUnitId;
				if (domain->GlobalMappingTable[evicted_lpa].TimeStamp > CurrentTimeStamp) {
					throw std::logic_error("Unexpected situation occured in handling GMT!");
				}
				domain->GlobalMappingTable[evicted_lpa].TimeStamp = CurrentTimeStamp;
				generateFlashWritebackRequestForMappingData(stream_id, evicted_lpa);
			}
		}
		domain->CMT->ReserveSlotForLpn(stream_id, lpa);
		generateFlashReadRequestForMappingData(stream_id, lpa);//consult GTD and create read transaction
		
		return MappingEntryRequestResult::FETCH_IN_FLIGHT;
	}

	void AddressMappingUnitPageLevel::generateFlashWritebackRequestForMappingData(const stream_id_type stream_id, const LPA_type lpn)
	{
		MVPN_type mvpn = getMVPN(lpn, stream_id);
		if (isMvpnLockedForGc(stream_id, mvpn)) {
			manageMappingTransactionFacingBarrier(stream_id, mvpn, false);
			domains[stream_id]->DepartingMappingEntries.insert(getMVPN(lpn, stream_id));
		} else {
			_ftl->TSU->PrepareForTransactionSubmit();

			//Writing back all dirty CMT entries that fall into the same translation virtual page (MVPN)
			unsigned int read_size = 0;
			page_status_type readSectorsBitmap = 0;
			LPA_type startLPN = getStartLPNInMVP(mvpn);
			LPA_type endLPN = getEndLPNInMVP(mvpn);
			for (LPA_type lpn_itr = startLPN; lpn_itr <= endLPN; lpn_itr++) {
				if (domains[stream_id]->CMT->Exists(stream_id, lpn_itr)) {
					if (domains[stream_id]->CMT->IsDirty(stream_id, lpn_itr)) {
						domains[stream_id]->CMT->MakeClean(stream_id, lpn_itr);
						domains[stream_id]->GlobalMappingTable[lpn_itr].PPA = domains[stream_id]->CMT->RetrievePpa(stream_id, lpn_itr);
					} else {
						page_status_type bitlocation = (((page_status_type)0x1) << (((lpn_itr - startLPN) * GTD_entry_size) / SECTOR_SIZE_IN_BYTE));
						if ((readSectorsBitmap & bitlocation) == 0) {
							readSectorsBitmap |= bitlocation;
							read_size += SECTOR_SIZE_IN_BYTE;
						}
					}
				}
			}

			//Read the unchaged mapping entries from flash to merge them with updated parts of MVPN
			NVMTransactionFlashRD* readTR = nullptr;
			MPPN_type mppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			/* N-59.  SEED AT BIRTH, PRESERVE THEREAFTER.  A translation page is internal FTL
			 * metadata whose placement identity is seeded once, when the page is first created
			 * by StoreMappingTableOnFlashAtStart, and preserved by every later rewrite.  The
			 * Global Translation Directory is where that identity lives: allocatePageInPlaneForTranslationWrite
			 * records it there after EVERY translation-page allocation, and translation GC
			 * already preserves it rather than re-deriving one.  Read it here, before that same
			 * function overwrites the entry below, so this writeback carries the identity the
			 * page being replaced actually has.
			 *
			 * This site used to pass *FDPPlacementIdentifierType::Null() -- {INVALID_VALUE,
			 * INVALID_VALUE} -- which is exactly what FlashBlockManagerFDP::validateFDPInfo
			 * exists to reject, so the first eviction of a dirty mapping page ended the
			 * simulation.  It must NOT instead take the handle of the host write that dirtied
			 * the page: one translation page covers a fixed window of consecutive LPAs chosen
			 * by lpa / Translation_entries_per_page, and those LPAs routinely carry several
			 * different user identities at once, so no user handle represents the page.
			 *
			 * By value, no allocation: asking the block manager for a fresh default here
			 * would discard the page's own identity, replacing it with the block
			 * manager's generic default -- a correctness reason to read the preserved
			 * identity below directly, independent of DefaultFDPInfo()'s own
			 * ownership convention (a non-owning pointer, safe to call but not to
			 * delete; see FlashBlockManagerFDP::DefaultFDPInfo()). */
			const FDPPlacementIdentifierType preserved_translation_identity(
				domains[stream_id]->GlobalTranslationDirectory[mvpn].reclaimGroupId,
				domains[stream_id]->GlobalTranslationDirectory[mvpn].reclaimUnitId);
			if (mppn != NO_MPPN) {
				readTR = new NVMTransactionFlashRD(Transaction_Source_Type::MAPPING, stream_id, read_size,
					mvpn, mppn, nullptr, mvpn, nullptr, readSectorsBitmap, CurrentTimeStamp);
				ppaToAddress(mppn, readTR->address);
				block_manager->readTransactionIssued(readTR->address);//Inform block_manager as soon as the transaction's target address is determined
				domains[stream_id]->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpn));
				_ftl->TSU->SubmitTransaction(readTR);
			}

			NVMTransactionFlashWR* writeTR = new NVMTransactionFlashWR(
				Transaction_Source_Type::MAPPING,
				stream_id,
				SECTOR_SIZE_IN_BYTE * sector_no_per_page,
				mvpn,
				mppn,
				nullptr,
				preserved_translation_identity,
				mvpn,
				readTR,
				(((page_status_type)0x1) << sector_no_per_page) - 1,
				CurrentTimeStamp);
			allocatePlaneForTranslationWrite(writeTR);
			allocatePageInPlaneForTranslationWrite(writeTR, mvpn, false);
			domains[stream_id]->DepartingMappingEntries.insert(getMVPN(lpn, stream_id));
			if (readTR != NULL) {
				readTR->RelatedWrite = writeTR;
			}
			_ftl->TSU->SubmitTransaction(writeTR);

			device_stats_.Total_flash_reads_for_mapping++;
			device_stats_.Total_flash_writes_for_mapping++;
			device_stats_.Total_flash_reads_for_mapping_per_stream[stream_id]++;
			device_stats_.Total_flash_writes_for_mapping_per_stream[stream_id]++;

			_ftl->TSU->Schedule();
		}
	}

	void AddressMappingUnitPageLevel::generateFlashReadRequestForMappingData(const stream_id_type stream_id, const LPA_type lpn)
	{
		MVPN_type mvpn = getMVPN(lpn, stream_id);

		/* N-58.  Total_translation_pages_no is the highest VALID MVPN, so only a strictly
		 * greater value is out of range.  `>=` refused the top translation page and ended the
		 * simulation on a legitimate access to it. */
		if (mvpn > domains[stream_id]->Total_translation_pages_no) {
			PRINT_ERROR("Out of range virtual translation page number!")
		}

		domains[stream_id]->ArrivingMappingEntries.insert(std::pair<MVPN_type, LPA_type>(mvpn, lpn));

		if (isMvpnLockedForGc(stream_id, mvpn)) {
			manageMappingTransactionFacingBarrier(stream_id, mvpn, true);
		} else {
			_ftl->TSU->PrepareForTransactionSubmit();

			PPA_type ppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;

			if (ppn == NO_MPPN){
				PRINT_ERROR("Reading an invalid physical flash page address in function generate_flash_read_request_for_mapping_data!")
			}

			NVMTransactionFlashRD* readTR = new NVMTransactionFlashRD(Transaction_Source_Type::MAPPING, stream_id,
					SECTOR_SIZE_IN_BYTE, NO_LPA, NO_PPA, nullptr, mvpn, ((page_status_type)0x1) << sector_no_per_page, CurrentTimeStamp);
			ppaToAddress(ppn, readTR->address);
			block_manager->readTransactionIssued(readTR->address);//Inform block_manager as soon as the transaction's target address is determined
			readTR->PPA = ppn;
			_ftl->TSU->SubmitTransaction(readTR);

			device_stats_.Total_flash_reads_for_mapping++;
			device_stats_.Total_flash_reads_for_mapping_per_stream[stream_id]++;

			_ftl->TSU->Schedule();
		}
	}

	inline void AddressMappingUnitPageLevel::handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction)
	{
		AddressMappingUnitPageLevel* self = static_cast<AddressMappingUnitPageLevel*>(context);
		//First check if the transaction source is Mapping Module
		if (transaction->source != Transaction_Source_Type::MAPPING) {
			return;
		}

		if (self->_idealMappingTable){
			throw std::logic_error("There should not be any flash read/write when ideal mapping is enabled!");
		}

		if (transaction->type == Transaction_Type::WRITE) {
			self->domains[transaction->Stream_id]->DepartingMappingEntries.erase((MVPN_type)((NVMTransactionFlashWR*)transaction)->Content);
		} else {
			/*If this is a read for an MVP that is required for merging unchanged mapping entries
			* (stored on flash) with those updated entries that are evicted from CMT*/
			if (((NVMTransactionFlashRD*)transaction)->RelatedWrite != nullptr) {
				((NVMTransactionFlashRD*)transaction)->RelatedWrite->RelatedRead = nullptr;
			}

			self->_ftl->TSU->PrepareForTransactionSubmit();
			/* N-62.  Set only when a RESERVATION is actually discharged below.  A mapping
			 * read can complete without that -- an update read for a writeback merge, or an
			 * LPA whose mapping arrived another way -- and those free no CMT slot, so they
			 * must not wake transactions that are waiting for one. */
			bool a_reservation_was_fulfilled = false;
			MVPN_type mvpn = (MVPN_type)((NVMTransactionFlashRD*)transaction)->Content;
			std::multimap<MVPN_type, LPA_type>::iterator it = self->domains[transaction->Stream_id]->ArrivingMappingEntries.find(mvpn);
			while (it != self->domains[transaction->Stream_id]->ArrivingMappingEntries.end()) {
				if ((*it).first == mvpn) {
					LPA_type lpa = (*it).second;

					//This mapping entry has arrived due to an update read request that is required for merging new and old mapping entries.
					//If that is the case, we should not insert it into CMT
					if (self->domains[transaction->Stream_id]->CMT->IsSlotReservedForLpnAndWaiting(transaction->Stream_id, lpa)) {
						a_reservation_was_fulfilled = true;
						self->domains[transaction->Stream_id]->CMT->InsertNewMappingInfo(
                                transaction->Stream_id,
                                lpa,
                                self->domains[transaction->Stream_id]->GlobalMappingTable[lpa].PPA,
                                self->domains[transaction->Stream_id]->GlobalMappingTable[lpa].WrittenStateBitmap,
							    self->domains[transaction->Stream_id]->GlobalMappingTable[lpa].reclaimGroupId,
							    self->domains[transaction->Stream_id]->GlobalMappingTable[lpa].reclaimUnitId);
						auto it2 = self->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.find(lpa);
						while (it2 != self->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.end() &&
							(*it2).first == lpa) {
							//Reads do not wait for a GC barrier (see AssignPpaAndDispatch).
							if (self->translateLpaToPpa(transaction->Stream_id, it2->second)) {
								self->_ftl->TSU->SubmitTransaction(it2->second);
							}
							else {
								self->mangeUnsuccessfulTranslation(it2->second);
							}
							self->domains[transaction->Stream_id]->Waiting_unmapped_read_transactions.erase(it2++);
						}
						it2 = self->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.find(lpa);
						while (it2 != self->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.end() &&
							(*it2).first == lpa) {
							if (self->isLpaLockedForGc(transaction->Stream_id, lpa)) {
								self->manageUserTransactionFacingBarrier(it2->second);
							} else {
								if (self->translateLpaToPpa(transaction->Stream_id, it2->second)) {
									self->_ftl->TSU->SubmitTransaction(it2->second);
									if (((NVMTransactionFlashWR*)it2->second)->RelatedRead != nullptr) {
										self->_ftl->TSU->SubmitTransaction(((NVMTransactionFlashWR*)it2->second)->RelatedRead);
									}
								} else {
									self->mangeUnsuccessfulTranslation(it2->second);
								}
							}
							self->domains[transaction->Stream_id]->Waiting_unmapped_program_transactions.erase(it2++);
						}
					}
				} else {
					break;
				}
				self->domains[transaction->Stream_id]->ArrivingMappingEntries.erase(it++);
			}
			self->_ftl->TSU->Schedule();

			/* N-62.  A WAITING slot just became VALID, so the CMT holds at least one
			 * evictable entry again.  That is the only event that can release a
			 * transaction stalled for want of a slot, and it is deliberately gated on an
			 * actual reservation being discharged rather than on arrival completion. */
			if (a_reservation_was_fulfilled) {
				self->serviceTransactionsWaitingForCmtSlot(transaction->Stream_id);
			}
		}
	}

	inline bool AddressMappingUnitPageLevel::isLpaLockedForGc(stream_id_type stream_id, LPA_type lpa)
	{
		return domains[stream_id]->Locked_LPAs.find(lpa) != domains[stream_id]->Locked_LPAs.end();
	}

	inline bool AddressMappingUnitPageLevel::isMvpnLockedForGc(stream_id_type stream_id, MVPN_type mvpn)
	{
		return domains[stream_id]->Locked_MVPNs.find(mvpn) != domains[stream_id]->Locked_MVPNs.end();
	}

	inline void AddressMappingUnitPageLevel::SetBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa)
	{
		auto itr = domains[stream_id]->Locked_LPAs.find(lpa);
		if (itr != domains[stream_id]->Locked_LPAs.end()) {
			PRINT_ERROR("Illegal operation: Locking an LPA that has already been locked!");
		}
		domains[stream_id]->Locked_LPAs.insert(lpa);
	}

	inline void AddressMappingUnitPageLevel::SetBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mvpn)
	{
		auto itr = domains[stream_id]->Locked_MVPNs.find(mvpn);
		if (itr != domains[stream_id]->Locked_MVPNs.end()) {
			PRINT_ERROR("Illegal operation: Locking an MVPN that has already been locked!");
		}
		domains[stream_id]->Locked_MVPNs.insert(mvpn);
	}

	void AddressMappingUnitPageLevel::InvalidateLpa(const stream_id_type stream_id, const LPA_type lpa)
	{
		/* Deallocation of one logical page: drop the mapping entry and mark the physical page
		 * it pointed at invalid.  This is deliberately the same block_manager->InvalidatePage
		 * call that allocatePageInPlaneForUserWrite makes when an overwrite supersedes a page,
		 * so a deallocated page and an overwritten one are indistinguishable to the block
		 * manager, and therefore to GC's victim selection.
		 *
		 * Two cases return without doing anything, both of them normal rather than errors:
		 *   - the LPA is locked because GC is moving it.  Invalidating underneath a page
		 *     movement in flight would strand the move.  The deallocate is dropped rather
		 *     than deferred, which is a real limitation and is recorded in the stage artifact.
		 *   - the LPA was never mapped.  Deallocating unwritten space is legal and idempotent,
		 *     so it is a silent no-op, not a diagnostic. */
		if (isLpaLockedForGc(stream_id, lpa)) {
			return;
		}
		AddressMappingDomain* domain = domains[stream_id];
		/* With a cached mapping table the entry may not be in the CMT, and GetPpa and
		 * UpdateMappingInfo assume it is.  A deallocate moves no data, so for such an LPA
		 * it reads and clears the global mapping table directly. */
		const bool resident = _idealMappingTable
			|| domain->MappingEntryAccessible(_idealMappingTable, stream_id, lpa)
			|| domain->MappingReservationInFlight(_idealMappingTable, stream_id, lpa);
		PPA_type ppa = resident ? domain->GetPpa(_idealMappingTable, stream_id, lpa)
			: domain->GlobalMappingTable[lpa].PPA;
		if (ppa == NO_PPA) {
			return;
		}
		NVM::FlashMemory::PhysicalPageAddress addr;
		ppaToAddress(ppa, addr);
		block_manager->InvalidatePage(addr);
		if (resident) {
			domain->UpdateMappingInfo(_idealMappingTable, stream_id, lpa, NO_PPA, 0, 0, 0);
		} else {
			GMTEntryType& entry = domain->GlobalMappingTable[lpa];
			entry.PPA = NO_PPA;
			entry.WrittenStateBitmap = 0;
			entry.reclaimGroupId = 0;
			entry.reclaimUnitId = 0;
			entry.TimeStamp = CurrentTimeStamp;
		}
	}

	inline void AddressMappingUnitPageLevel::SetBarrierForAccessingPhysicalBlock(const NVM::FlashMemory::PhysicalPageAddress& block_address)
	{
		//The LPAs are actually not known until they are read one-by-one from flash storage. But, to reduce MQSim's complexity, we assume that LPAs are stored in DRAM and thus no read from flash storage is needed.
		BlockPoolSlotType* block = &(block_manager->plane_manager[block_address.ChannelID][block_address.ChipID][block_address.DieID][block_address.PlaneID].Blocks[block_address.BlockID]);
		NVM::FlashMemory::PhysicalPageAddress addr(block_address);
		/* M2.5 Checkpoint 4.  pageID here is Current_page_write_index's own
		 * LOGICAL write index; a PSLC block's physical page is strided
		 * (PslcCapacityModel.h §2.2a), a native block's is not (stride 1, so
		 * this is unchanged for every pre-Checkpoint-4 block, including every
		 * block on a device where pSLC is disabled). This function previously
		 * assumed logical and physical page IDs always coincide -- true for
		 * every block this function had ever been called on before fold-back
		 * introduced a PSLC-mode victim, caught by test_pslc_foldback_
		 * migration.cpp's own real-dispatch run reading a bogus NO_LPA
		 * metadata value back from an unstrided physical address. */
		const bool is_pslc_block = (block->Mode == BlockDensityMode::PSLC);
		for (flash_page_ID_type pageID = 0; pageID < block->Current_page_write_index; pageID++) {
			const flash_page_ID_type physical_page_id = is_pslc_block
				? PslcCapacity::PhysicalPageIdForLogicalWrite(pageID, BlockDensityMode::PSLC, block_manager->GetFlashTechnology())
				: pageID;
			if (block_manager->IsPageValid(block, physical_page_id)) {
				addr.PageID = physical_page_id;

				if (block->Holds_mapping_data) {
					MVPN_type mpvn = (MVPN_type)flash_controller->GetMetadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					/* GlobalTranslationDirectory is a plain array of Total_translation_pages_no + 1
					 * entries, indexed 0..Total_translation_pages_no -- the range its constructor
					 * allocates and initialises, and the range the directory scan in
					 * getPagesWrittenInMVPN walks.  The last index is reachable because an MVPN is
					 * lpa / no_of_translation_entries_per_page and the highest valid LPA is
					 * availableLogicalPageNo - 1, which lands on Total_translation_pages_no whenever
					 * the capacity is not an exact multiple of the entries per page.
					 *
					 * The value checked here comes from a flash page's metadata, so it is only an
					 * MVPN if this really is a translation block.  When a data block is mislabelled
					 * Holds_mapping_data, the metadata is a data LPA -- up to availableLogicalPageNo,
					 * hundreds of times the directory's length -- and indexing with it is undefined
					 * behaviour reached before any diagnostic can report it.  That was N-51, whose
					 * cause was one-shot frontier replacement taking a mapping block for a data
					 * frontier.  Check before dereferencing, and fail with the address in hand
					 * rather than treating the page as data or inventing an MPPN: with the block
					 * type fixed this cannot fire, so if it does, some other path has mislabelled a
					 * block and continuing would hide it. */
					if (mpvn > domains[block->Stream_id]->Total_translation_pages_no) {
						PRINT_ERROR("Out-of-range MVPN " << mpvn << " read from a page of a block marked as holding mapping data, while locking a physical block for GC! Stream: " << block->Stream_id
							<< " address: " << addr.ChannelID << "@" << addr.ChipID << "@" << addr.DieID << "@" << addr.PlaneID << "@" << addr.BlockID << "@" << addr.PageID
							<< " (translation page count " << domains[block->Stream_id]->Total_translation_pages_no + 1 << "). The block is not a translation block.")
					}
					if (domains[block->Stream_id]->GlobalTranslationDirectory[mpvn].MPPN != addressToPpa(addr)) {
						PRINT_ERROR("Inconsistency in the global translation directory when locking an MPVN!")
					}
					SetBarrierForAccessingMvpn(block->Stream_id, mpvn);
				} else {
					LPA_type lpa = flash_controller->GetMetadata(addr.ChannelID, addr.ChipID, addr.DieID, addr.PlaneID, addr.BlockID, addr.PageID);
					/* A page the block reports valid below its write index must have been
					 * programmed, so its metadata must name a real LPA.  GlobalMappingTable
					 * is a plain array, so indexing it with NO_LPA is undefined behaviour
					 * rather than a bounds error, and it used to happen here before the
					 * diagnostic below could report anything: that was Q-07, whose cause was
					 * one-shot sealing leaving abandoned pages marked valid.  Check the LPA
					 * against the domain's own logical capacity and fail with the physical
					 * address still in hand.  Do not skip the page and do not invent a PPA:
					 * after the sealing fix this cannot fire on a consistent device, so if
					 * it does, some other path has produced a phantom valid page and
					 * continuing would hide it. */
					if (lpa >= domains[block->Stream_id]->availableLogicalPageNo) {
						PRINT_ERROR("Invalid LPA " << lpa << " read from a page that the block reports valid, while locking a physical block for GC! Stream: " << block->Stream_id
							<< " address: " << addr.ChannelID << "@" << addr.ChipID << "@" << addr.DieID << "@" << addr.PlaneID << "@" << addr.BlockID << "@" << addr.PageID
							<< " (logical page count " << domains[block->Stream_id]->availableLogicalPageNo << "). The page was never programmed.")
					}
					LPA_type ppa = domains[block->Stream_id]->GlobalMappingTable[lpa].PPA;
					if (domains[block->Stream_id]->CMT->Exists(block->Stream_id, lpa)) {
						ppa = domains[block->Stream_id]->CMT->RetrievePpa(block->Stream_id, lpa);
					}
					if (ppa != addressToPpa(addr)) {
						PRINT_ERROR("Inconsistency in the global mapping table when locking an LPA! Stream: " << block->Stream_id << "LPA: " << lpa << " PPA: " << ppa << " addressToPPa: " << addressToPpa(addr))
					}
					SetBarrierForAccessingLpa(block->Stream_id, lpa);
				}
			}
		}
	}

	inline void AddressMappingUnitPageLevel::RemoveBarrierForAccessingLpa(stream_id_type stream_id, LPA_type lpa)
	{
		auto itr = domains[stream_id]->Locked_LPAs.find(lpa);
		if (itr == domains[stream_id]->Locked_LPAs.end()) {
			PRINT_ERROR("Illegal operation: Unlocking an LPA that has not been locked!");
		}
		domains[stream_id]->Locked_LPAs.erase(itr);

		/* User transactions that arrived while this LPA was locked for GC are RE-DISPATCHED now
		 * that the page has moved: the mapping table already points at the GC copy, so a read is
		 * served from the new location and a write allocates a fresh page, and each completes
		 * through the PHY like any other transaction.
		 *
		 * The code this replaces "assumed" them serviced. It called THIS unit's own serviced
		 * handler -- whose first statement is
		 *
		 *     if (transaction->source != Transaction_Source_Type::MAPPING) return;
		 *
		 * so for a USERIO transaction it did nothing at all -- and then DELETED the transaction.
		 * The owning UserRequest's Transaction_list kept the dangling pointer, its completion
		 * condition was never met, and the host request was silently lost.
		 *
		 * Reproduced on this baseline before the fix: a 2-channel / 1-chip device, 64 blocks per
		 * plane, 50% reads over a 10% working set at 85% occupancy reported
		 * "generated: 5005 serviced: 4973" -- 32 requests lost, 0.64%, identical on repeat runs,
		 * and the run died at 5005 of the 30000 requested because the lost requests never
		 * completed. It fires exactly when a user access hits an LPA whose page GC is copying,
		 * which is why a configuration whose GC victims hold no valid pages never showed it.
		 *
		 * Ported from commit ed922fdf7428. */
		std::list<NVMTransactionFlash*> released;
		auto read_tr = domains[stream_id]->Read_transactions_behind_LPA_barrier.find(lpa);
		while (read_tr != domains[stream_id]->Read_transactions_behind_LPA_barrier.end()) {
			released.push_back((*read_tr).second);
			domains[stream_id]->Read_transactions_behind_LPA_barrier.erase(read_tr);
			read_tr = domains[stream_id]->Read_transactions_behind_LPA_barrier.find(lpa);
		}
		auto write_tr = domains[stream_id]->Write_transactions_behind_LPA_barrier.find(lpa);
		while (write_tr != domains[stream_id]->Write_transactions_behind_LPA_barrier.end()) {
			released.push_back((*write_tr).second);
			domains[stream_id]->Write_transactions_behind_LPA_barrier.erase(write_tr);
			write_tr = domains[stream_id]->Write_transactions_behind_LPA_barrier.find(lpa);
		}
		if (released.size() > 0) {
			_ftl->TSU->PrepareForTransactionSubmit();
			for (NVMTransactionFlash* tr : released) {
				queryCmt(tr);
				if (tr->physicalAddressDetermined) {
					_ftl->TSU->SubmitTransaction(tr);
					if (tr->type == Transaction_Type::WRITE && ((NVMTransactionFlashWR*)tr)->RelatedRead != nullptr) {
						_ftl->TSU->SubmitTransaction(((NVMTransactionFlashWR*)tr)->RelatedRead);
					}
				}
			}
			_ftl->TSU->Schedule();
		}
	}

	inline void AddressMappingUnitPageLevel::RemoveBarrierForAccessingMvpn(stream_id_type stream_id, MVPN_type mvpn)
	{
		auto itr = domains[stream_id]->Locked_MVPNs.find(mvpn);
		if (itr == domains[stream_id]->Locked_MVPNs.end()) {
			PRINT_ERROR("Illegal operation: Unlocking an MVPN that has not been locked!");
		}
		domains[stream_id]->Locked_MVPNs.erase(itr);

		//If there are read requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution
		if (domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.find(mvpn) != domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.end()) {
			domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.erase(mvpn);
			PPA_type ppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			if (ppn == NO_MPPN) {
				PRINT_ERROR("Reading an invalid physical flash page address in function generate_flash_read_request_for_mapping_data!")
			}

			NVMTransactionFlashRD* readTR = new NVMTransactionFlashRD(Transaction_Source_Type::MAPPING, stream_id,
					SECTOR_SIZE_IN_BYTE, NO_LPA, NO_PPA, nullptr, mvpn, ((page_status_type)0x1) << sector_no_per_page, CurrentTimeStamp);
			ppaToAddress(ppn, readTR->address);
			readTR->PPA = ppn;
			device_stats_.Total_flash_reads_for_mapping++;
			device_stats_.Total_flash_reads_for_mapping_per_stream[stream_id]++;

			handleTransactionServicedSignalFromPHY(this, readTR);
			
			delete readTR;
		}

		//If there are write requests waiting behind the barrier, then MQSim assumes they can be serviced with the actual page data that is accessed during GC execution. This may not be 100% true for all write requests, but, to avoid more complexity in the simulation, we accept this assumption.
		if (domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.find(mvpn) != domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.end()) {
			domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.erase(mvpn);
			//Writing back all dirty CMT entries that fall into the same translation virtual page (MVPN)
			LPA_type start_lpn = getStartLPNInMVP(mvpn);
			LPA_type end_lpn = getEndLPNInMVP(mvpn);
			for (LPA_type lpn_itr = start_lpn; lpn_itr <= end_lpn; lpn_itr++) {
				if (domains[stream_id]->CMT->Exists(stream_id, lpn_itr)) {
					if (domains[stream_id]->CMT->IsDirty(stream_id, lpn_itr)) {
						domains[stream_id]->CMT->MakeClean(stream_id, lpn_itr);
					}
					/* The not-dirty branch used to track which sectors
					 * would need re-reading from flash to merge with this
					 * writeback (read_size/readSectorsBitmap), but never
					 * actually constructed or issued that read anywhere --
					 * confirmed dead bookkeeping with no observable effect,
					 * consistent with (not contradicting) this function's
					 * own documented design: the enclosing comment already
					 * states writes waiting behind this barrier are serviced
					 * from the data GC's own access already brought in,
					 * "not 100% true... but accepted" as a deliberate
					 * simplification, the same way the read-side branch
					 * just above never issues a merge-read either. */
				}
			}

			//Read the unchaged mapping entries from flash to merge them with updated parts of MVPN
			MPPN_type mppn = domains[stream_id]->GlobalTranslationDirectory[mvpn].MPPN;
			NVMTransactionFlashWR* writeTR = new NVMTransactionFlashWR(
				Transaction_Source_Type::MAPPING,
				stream_id,
				SECTOR_SIZE_IN_BYTE * sector_no_per_page,
				mvpn,
				mppn,
				nullptr,
				*FDPPlacementIdentifierType::Null(),
				mvpn,
				nullptr,
				(((page_status_type)0x1) << sector_no_per_page) - 1,
				CurrentTimeStamp);

			device_stats_.Total_flash_reads_for_mapping++;
			device_stats_.Total_flash_writes_for_mapping++;
			device_stats_.Total_flash_reads_for_mapping_per_stream[stream_id]++;
			device_stats_.Total_flash_writes_for_mapping_per_stream[stream_id]++;

			handleTransactionServicedSignalFromPHY(this, writeTR);

			delete writeTR;
		}
	}

	inline void AddressMappingUnitPageLevel::manageUserTransactionFacingBarrier(NVMTransactionFlash* transaction)
	{
		std::pair<LPA_type, NVMTransactionFlash*> entry(transaction->LPA, transaction);
		if (transaction->type == Transaction_Type::READ) {
			domains[transaction->Stream_id]->Read_transactions_behind_LPA_barrier.insert(entry);
		} else {
			domains[transaction->Stream_id]->Write_transactions_behind_LPA_barrier.insert(entry);
		}
	}

	inline void AddressMappingUnitPageLevel::manageMappingTransactionFacingBarrier(stream_id_type stream_id, MVPN_type mvpn, bool read)
	{
		if (read) {
			domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.insert(mvpn);
		} else {
			domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.insert(mvpn);
		}
	}

	void AddressMappingUnitPageLevel::mangeUnsuccessfulTranslation(NVMTransactionFlash* transaction)
	{
		/* N-61.  A READ can now also fail translation -- for capacity, before anything
		 * was materialized for it -- so it waits in its own per-plane queue instead of
		 * being cast to NVMTransactionFlashWR* and dispatched down the write drain. */
		if (transaction->type == Transaction_Type::READ) {
			Read_transactions_for_overfull_planes[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID].push_back((NVMTransactionFlashRD*)transaction);
		} else {
			//Currently, the only unsuccessfull translation would be for program translations that are accessing a plane that is running out of free pages
			Write_transactions_for_overfull_planes[transaction->address.ChannelID][transaction->address.ChipID][transaction->address.DieID][transaction->address.PlaneID].push_back((NVMTransactionFlashWR*)transaction);
		}

		/* Nothing else proactively re-examines GC need for THIS plane at THIS moment --
		 * every existing CheckGcRequired call site responds to a write/read/erase event
		 * that happens to land here, never to a transaction becoming stranded itself.
		 * Once host-side generation finishes (or the device-wide admission gate this
		 * parking can itself help trip -- see HasOverfullPendingTransactions -- goes
		 * permanently false), no such incidental event may ever occur on this plane
		 * again, and a parked transaction with no one asking GC to free a page for it
		 * would never be revisited. Asking here, at the moment of parking, needs no
		 * further event to arrive: GCAndWLUnitBase::CheckGcRequired's own admission
		 * invariants (max_ongoing_gc_reqs_per_plane, the N-61 F > K rule) are
		 * unconditional and unchanged, so this can at most ask for an episode that was
		 * already going to be considered eventually -- it only guarantees the asking
		 * happens.
		 *
		 * Guarded: a unit test exercising this class in isolation (no TSU/PHY/chip
		 * model behind it) legitimately leaves GC_and_WL_Unit unset -- FTL's own
		 * constructor already treats that as an expected, checked state (see
		 * FTL.cpp's own `if (this->GC_and_WL_Unit == nullptr)`), not a construction
		 * error -- and has no need for this immediate trigger, since nothing in such
		 * a rig can ever let a plane's pool recover out from under a parked write. */
		if (_ftl->GC_and_WL_Unit != nullptr) {
			_ftl->GC_and_WL_Unit->CheckGcRequired(block_manager->GetPoolSize(transaction->address), transaction->address);
		}
	}

	/* N-62.  Retries transactions that stalled because every CMT slot was a mapping
	 * reservation.  They own nothing: no slot, no ArrivingMappingEntries record, no
	 * flash read -- so there is nothing to resume INTO and no partial state to unwind.
	 * Each is simply re-asked through `queryCmt`, the one entry point that re-tests
	 * residency, joins an existing fetch for the same MVPN, starts a new one, or
	 * stalls again. That also makes same-LPA concurrency fall out for free: whichever
	 * transaction is retried first takes the slot, and the rest coalesce onto its
	 * fetch through the ordinary `IsSlotReservedForLpnAndWaiting` path.
	 *
	 * Custody first, as N-60 established: `queryCmt` can push straight back onto this
	 * same list, so the candidates are spliced out and the live list left empty.
	 * Iterating the live list instead would let one pass revisit a transaction it had
	 * just re-stalled. */
	void AddressMappingUnitPageLevel::serviceTransactionsWaitingForCmtSlot(const stream_id_type stream_id)
	{
		std::list<NVMTransactionFlash*>& waiting_list = domains[stream_id]->Transactions_waiting_for_cmt_slot;
		if (waiting_list.empty()) {
			return;
		}

		std::list<NVMTransactionFlash*> retrying;
		retrying.splice(retrying.begin(), waiting_list);

		_ftl->TSU->PrepareForTransactionSubmit();
		while (!retrying.empty()) {
			NVMTransactionFlash* transaction = retrying.front();
			retrying.pop_front();

			/* A write whose LPA is locked for GC faces the barrier first, exactly as it
			 * would on every other dispatch path (N-50). */
			if (transaction->type == Transaction_Type::WRITE
				&& isLpaLockedForGc(transaction->Stream_id, transaction->LPA)) {
				manageUserTransactionFacingBarrier(transaction);
				continue;
			}

			queryCmt(transaction);
			if (transaction->physicalAddressDetermined) {
				_ftl->TSU->SubmitTransaction(transaction);
				if (transaction->type == Transaction_Type::WRITE
					&& ((NVMTransactionFlashWR*)transaction)->RelatedRead != nullptr) {
					_ftl->TSU->SubmitTransaction(((NVMTransactionFlashWR*)transaction)->RelatedRead);
				}
			}
		}
		_ftl->TSU->Schedule();
	}

	bool AddressMappingUnitPageLevel::HasOverfullPendingTransactions(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const
	{
		return !Write_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].empty()
			|| !Read_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].empty();
	}

	std::pair<size_t, size_t> AddressMappingUnitPageLevel::OverfullPendingTransactionCounts(const NVM::FlashMemory::PhysicalPageAddress& plane_address) const
	{
		return {
			Read_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size(),
			Write_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID].size()
		};
	}

	size_t AddressMappingUnitPageLevel::TotalBarrierAndCmtWaiterCount() const
	{
		size_t total = 0;
		for (unsigned int stream_id = 0; stream_id < no_of_input_streams; stream_id++) {
			if (domains[stream_id] == nullptr) {
				continue;
			}
			total += domains[stream_id]->Transactions_waiting_for_cmt_slot.size();
			total += domains[stream_id]->Read_transactions_behind_LPA_barrier.size();
			total += domains[stream_id]->Write_transactions_behind_LPA_barrier.size();
			total += domains[stream_id]->MVPN_read_transactions_waiting_behind_barrier.size();
			total += domains[stream_id]->MVPN_write_transaction_waiting_behind_barrier.size();
		}
		return total;
	}

	void AddressMappingUnitPageLevel::StartServicingWritesForOverfullPlane(const NVM::FlashMemory::PhysicalPageAddress plane_address)
	{
		std::list<NVMTransactionFlashWR*>& waiting_write_list = Write_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];

		/* N-60.  Take custody of the whole queue before re-dispatching any of it.
		 *
		 * A write parked here keeps NO claim on its CMT entry: entries are not pinned, and
		 * `CachedMappingTable::EvictOneSlot` removes whatever is at the LRU tail whenever
		 * admission pressure needs a slot.  So by the time this drain runs -- it runs from the
		 * GC erase completion handler, arbitrarily later -- a parked write's mapping may be
		 * gone.  This loop called `translateLpaToPpa` unconditionally, which reaches
		 * `RetrievePpa` and asserts that the LPA is resident; on a supported configuration
		 * (non-ideal mapping, a small CMT) 73 of 194 parked writes were measured non-resident
		 * at a single drain.  Writes that HAVE lost residency are now re-admitted through
		 * `queryCmt`, exactly as `RemoveBarrierForAccessingLpa` already does for
		 * barrier-released writes; writes that have not are translated directly, as before.
		 *
		 * Re-admission may re-park the write through `mangeUnsuccessfulTranslation`, which
		 * push_backs onto THIS list.  Iterating the live list while that can happen would let
		 * the same drain pass visit the re-parked write again, so the candidates are spliced
		 * into local custody first and the live list is left empty for `queryCmt` to push into.
		 *
		 * Stop-on-first-failure and FIFO order are preserved: on the first write that does not
		 * complete, the unprocessed tail is spliced back to the END of the live list, behind
		 * anything `queryCmt` re-parked, so the original order is restored. */
		std::list<NVMTransactionFlashWR*> draining;
		draining.splice(draining.begin(), waiting_write_list);

		_ftl->TSU->PrepareForTransactionSubmit();
		while (!draining.empty()) {
			NVMTransactionFlashWR* program = draining.front();
			draining.pop_front();
			/* This drain runs from the GC erase completion handler, so garbage collection may
			 * still be migrating pages of ANOTHER block in this plane, holding LPA barriers for
			 * them.  A write parked here for want of free pages must face that barrier exactly as
			 * it would on any other path: AssignPpaAndDispatch and the CMT-arrival release both
			 * test it and park the write behind the LPA instead of translating it.
			 *
			 * Without this test the drain went straight to translateLpaToPpa, which allocates a
			 * page and commits the mapping.  A foreground write could therefore supersede the
			 * mapping of an LPA while GC was still reading that LPA's old page, and when the GC
			 * read completed the mapping no longer named the PPA it had been read from -- the
			 * condition GCAndWLUnitBase reports as "Inconsistency found when moving a page for
			 * GC/WL!".  Had that check not been there, GC would have gone on to write the stale
			 * copy and point the LPA at it, discarding the newer host write.
			 *
			 * Parking removes the transaction from this list; RemoveBarrierForAccessingLpa
			 * re-dispatches it through queryCmt, which either issues it or, if the plane is still
			 * short of free pages, returns it here through mangeUnsuccessfulTranslation.  The scan
			 * continues rather than breaking, because a barrier on one LPA says nothing about the
			 * writes behind it -- before this test those writes were reached too. */
			if (isLpaLockedForGc(program->Stream_id, program->LPA)) {
				manageUserTransactionFacingBarrier(program);
				continue;
			}
			/* N-60.  SELECTIVE RE-ADMISSION.  translateLpaToPpa's precondition is that the
			 * LPA's mapping is reachable; `MappingEntryAccessible` is exactly that predicate,
			 * and it is side-effect free -- under an ideal mapping table it returns true
			 * outright, and otherwise it is `CachedMappingTable::Exists`, a lookup that touches
			 * no counter and does not reorder the LRU list.  Nothing separates it from the
			 * `RetrievePpa` inside translateLpaToPpa: that call is the first statement of
			 * translateLpaToPpa, so no allocation, eviction or scheduling can intervene.
			 *
			 * When the precondition already holds, this write is translated by the same direct
			 * call the drain has always made.  That keeps every unaffected configuration -- an
			 * ideal mapping table, where this defect is unreachable because RetrievePpa is never
			 * called, and a non-ideal table whose entry is still resident -- byte-identical,
			 * accounting included.  Routing those through queryCmt would have counted a CMT
			 * query the old path never made, which moved statistics in configurations that have
			 * nothing to do with this defect.
			 *
			 * Only when a non-ideal mapping has actually lost its CMT entry while the write sat
			 * parked does the write need re-admitting, and queryCmt is the one path that does
			 * it: it transfers the write to exactly one destination on every outcome -- left
			 * translated for us to submit, re-parked here when the plane is still short of free
			 * pages, or queued on Waiting_unmapped_program_transactions when the mapping has to
			 * be read from flash.  It is never left without an owner and never inserted twice,
			 * which is why nothing below re-inserts it. */
			if (domains[program->Stream_id]->MappingEntryAccessible(_idealMappingTable, program->Stream_id, program->LPA)) {
				if (translateLpaToPpa(program->Stream_id, program)) {
					_ftl->TSU->SubmitTransaction(program);
					if (program->RelatedRead != nullptr) {
						_ftl->TSU->SubmitTransaction(program->RelatedRead);
					}
					continue;
				}
				/* The plane is still short of free pages.  Unlike queryCmt, a bare
				 * translateLpaToPpa does NOT re-park -- `mangeUnsuccessfulTranslation` is
				 * queryCmt's call, not its own -- so this write would be dropped if it were
				 * simply abandoned here.  Return it to the head of local custody; the single
				 * splice below then restores the live list to exactly the order the pre-N60
				 * loop left behind when it broke without erasing. */
				draining.push_front(program);
				break;
			}
			/* N-61.  `queryCmt` can end in two completely different places, and the drain
			 * used to break on both.
			 *
			 *   TRANSFERRED_TO_MAPPING_WAIT -- the CMT entry was gone, so the write now
			 *     waits in `Waiting_unmapped_program_transactions` for its own mapping page.
			 *     It has left this queue and owes nothing to capacity; the writes BEHIND it
			 *     are unrelated and may well be serviceable right now.
			 *
			 *   REPARKED_FOR_CAPACITY -- translation failed for want of free pages and
			 *     `mangeUnsuccessfulTranslation` pushed the write back onto the live list.
			 *     That is real backpressure and the scan must stop, as it always has.
			 *
			 * Breaking on the first case is what wedged the FDP 80-block cell: one write
			 * whose mapping had been evicted stopped the drain, and the 120 writes behind it
			 * stayed parked at F=10 and F=11 -- with the throttle OFF and capacity
			 * available -- because this drain runs only from GC erase completion and, once
			 * capacity had recovered, no further erase was coming.
			 *
			 * The live list is the discriminator and needs no new plumbing: it was spliced
			 * empty above, and `mangeUnsuccessfulTranslation` is the only thing that can put
			 * anything back into it during this call. */
			const size_t reparked_before = waiting_write_list.size();
			queryCmt(program);
			if (program->physicalAddressDetermined) {
				_ftl->TSU->SubmitTransaction(program);
				if (program->RelatedRead != nullptr) {
					_ftl->TSU->SubmitTransaction(program->RelatedRead);
				}
				continue;
			}
			if (waiting_write_list.size() > reparked_before) {
				//Real capacity backpressure: it re-parked itself, and the untouched tail
				//goes back to the live list behind it, preserving FIFO order.
				break;
			}
			//Ownership transferred to the mapping-wait subsystem.  It is no longer ours,
			//and the writes behind it have not been asked yet.
			continue;
		}
		waiting_write_list.splice(waiting_write_list.end(), draining);
		_ftl->TSU->Schedule();

		/* N-61.  Synthetic reads deferred before a frontier rollover.  An erase has just
		 * returned a block to this plane -- the only runtime event that grows the pool,
		 * and already the event this function is wired to.
		 *
		 * Each is re-admitted through `queryCmt`, the entry point
		 * `RemoveBarrierForAccessingLpa` already uses for released transactions.  That
		 * re-reads `GetPpa`, so a read whose LPA was mapped by someone else while it
		 * waited takes that mapping instead of creating a second synthetic page, and a
		 * read whose CMT entry is gone is handed to the mapping-wait subsystem -- which
		 * N-62 made trustworthy.  A read still facing the gate re-parks on the live list
		 * through `mangeUnsuccessfulTranslation`; the candidates are in local custody, so
		 * this pass cannot revisit it.  There is no stop-on-first-failure here: unlike a
		 * write, a deferred read holds no FIFO backpressure contract, and each one
		 * re-evaluates the gate for itself. */
		std::list<NVMTransactionFlashRD*>& waiting_read_list =
			Read_transactions_for_overfull_planes[plane_address.ChannelID][plane_address.ChipID][plane_address.DieID][plane_address.PlaneID];
		if (!waiting_read_list.empty()) {
			std::list<NVMTransactionFlashRD*> read_draining;
			read_draining.splice(read_draining.begin(), waiting_read_list);

			_ftl->TSU->PrepareForTransactionSubmit();
			while (!read_draining.empty()) {
				NVMTransactionFlashRD* read = read_draining.front();
				read_draining.pop_front();
				queryCmt(read);
				if (read->physicalAddressDetermined) {
					_ftl->TSU->SubmitTransaction(read);
				}
			}
			_ftl->TSU->Schedule();
		}
	}
}
