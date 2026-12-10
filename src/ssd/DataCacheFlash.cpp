#include "DataCacheFlash.h"
#include <assert.h>
#include <stdexcept>


namespace SSD_Components
{
	DataCacheFlash::DataCacheFlash(unsigned int capacity_in_pages) : capacity_in_pages(capacity_in_pages)
	{
		lru_head_sentinel_.lru_next = &lru_tail_sentinel_;
		lru_tail_sentinel_.lru_prev = &lru_head_sentinel_;
		dirty_head_sentinel_.dirty_next = &dirty_tail_sentinel_;
		dirty_tail_sentinel_.dirty_prev = &dirty_head_sentinel_;

		if (capacity_in_pages > 0) {
			pool_ = new DataCacheSlotType[capacity_in_pages];
			for (unsigned int i = 0; i < capacity_in_pages; i++) {
				pool_[i].lru_next = free_list_;
				free_list_ = &pool_[i];
			}
		}
	}

	DataCacheFlash::~DataCacheFlash()
	{
		delete[] pool_;
	}

	// ── Intrusive LRU list helpers ──────────────────────────────────────

	void DataCacheFlash::lruPushFront(DataCacheSlotType* node)
	{
		node->lru_next = lru_head_sentinel_.lru_next;
		node->lru_prev = &lru_head_sentinel_;
		lru_head_sentinel_.lru_next->lru_prev = node;
		lru_head_sentinel_.lru_next = node;
	}

	void DataCacheFlash::lruRemove(DataCacheSlotType* node)
	{
		node->lru_prev->lru_next = node->lru_next;
		node->lru_next->lru_prev = node->lru_prev;
		node->lru_prev = nullptr;
		node->lru_next = nullptr;
	}

	void DataCacheFlash::lruMoveToFront(DataCacheSlotType* node)
	{
		node->lru_prev->lru_next = node->lru_next;
		node->lru_next->lru_prev = node->lru_prev;
		node->lru_next = lru_head_sentinel_.lru_next;
		node->lru_prev = &lru_head_sentinel_;
		lru_head_sentinel_.lru_next->lru_prev = node;
		lru_head_sentinel_.lru_next = node;
	}

	// ── Intrusive dirty list helpers ────────────────────────────────────

	void DataCacheFlash::dirtyPushFront(DataCacheSlotType* node)
	{
		node->dirty_next = dirty_head_sentinel_.dirty_next;
		node->dirty_prev = &dirty_head_sentinel_;
		dirty_head_sentinel_.dirty_next->dirty_prev = node;
		dirty_head_sentinel_.dirty_next = node;
		node->in_dirty_list = true;
	}

	void DataCacheFlash::dirtyRemove(DataCacheSlotType* node)
	{
		node->dirty_prev->dirty_next = node->dirty_next;
		node->dirty_next->dirty_prev = node->dirty_prev;
		node->dirty_prev = nullptr;
		node->dirty_next = nullptr;
		node->in_dirty_list = false;
	}

	void DataCacheFlash::dirtyMoveToFront(DataCacheSlotType* node)
	{
		node->dirty_prev->dirty_next = node->dirty_next;
		node->dirty_next->dirty_prev = node->dirty_prev;
		node->dirty_next = dirty_head_sentinel_.dirty_next;
		node->dirty_prev = &dirty_head_sentinel_;
		dirty_head_sentinel_.dirty_next->dirty_prev = node;
		dirty_head_sentinel_.dirty_next = node;
	}

	// ── Object pool helpers ─────────────────────────────────────────────

	DataCacheSlotType* DataCacheFlash::allocateSlot()
	{
		assert(free_list_ != nullptr);
		DataCacheSlotType* slot = free_list_;
		free_list_ = free_list_->lru_next;
		slot->lru_prev = nullptr;
		slot->lru_next = nullptr;
		slot->dirty_prev = nullptr;
		slot->dirty_next = nullptr;
		slot->in_dirty_list = false;
		return slot;
	}

	void DataCacheFlash::deallocateSlot(DataCacheSlotType* node)
	{
		node->lru_next = free_list_;
		free_list_ = node;
	}

	// ── Public API ──────────────────────────────────────────────────────

	bool DataCacheFlash::Exists(const stream_id_type stream_id, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		return slots.find(key) != slots.end();
	}

	DataCacheSlotType DataCacheFlash::GetSlot(const stream_id_type stream_id, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		DataCacheSlotType* slot = it->second;

		if (slot != lru_head_sentinel_.lru_next) {
			lruMoveToFront(slot);
		}
		if (slot->in_dirty_list && slot != dirty_head_sentinel_.dirty_next) {
			dirtyMoveToFront(slot);
		}

		return *slot;
	}

	bool DataCacheFlash::CheckFreeSlotAvailability()
	{
		return slots.size() < capacity_in_pages;
	}

	bool DataCacheFlash::CheckFreeSlotAvailability(unsigned int no_of_slots)
	{
		return slots.size() + no_of_slots <= capacity_in_pages;
	}

	bool DataCacheFlash::Empty()
	{
		return slots.size() == 0;
	}

	bool DataCacheFlash::Full()
	{
		return slots.size() == capacity_in_pages;
	}

	DataCacheSlotType DataCacheFlash::EvictOneSlotLru()
	{
		assert(slots.size() > 0);
		DataCacheSlotType* victim = lru_tail_sentinel_.lru_prev;
		assert(victim != &lru_head_sentinel_);

		if (victim->Status == Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
			dirty_no_writeback_count_--;
		}
		if (victim->in_dirty_list) {
			dirtyRemove(victim);
		}

		LPA_type key = LPN_TO_UNIQUE_KEY(victim->Stream_id, victim->LPA);
		slots.erase(key);
		DataCacheSlotType evicted_item = *victim;
		lruRemove(victim);
		deallocateSlot(victim);

		return evicted_item;
	}

	void DataCacheFlash::ChangeSlotStatusToWriteback(const stream_id_type stream_id, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		if (it->second->Status == Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
			dirty_no_writeback_count_--;
			if (it->second->in_dirty_list) {
				dirtyRemove(it->second);
			}
		}
		it->second->Status = Cache_Slot_Status::DIRTY_FLASH_WRITEBACK;
	}

	void DataCacheFlash::InsertReadData(
		const stream_id_type stream_id,
		const LPA_type lpn,
		const data_cache_content_type content,
		const data_timestamp_type timestamp,
		const page_status_type state_bitmap_of_read_sectors)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);

		if (slots.find(key) != slots.end()) {
			throw std::logic_error("Duplicate LPA insertion into data cache!");
		}
		if (slots.size() >= capacity_in_pages) {
			throw std::logic_error("Data cache overfull!");
		}

		DataCacheSlotType* cache_slot = allocateSlot();
		cache_slot->LPA = lpn;
		cache_slot->Stream_id = stream_id;
		cache_slot->State_bitmap_of_existing_sectors = state_bitmap_of_read_sectors;
		cache_slot->Content = content;
		cache_slot->Timestamp = timestamp;
		cache_slot->Status = Cache_Slot_Status::CLEAN;
		lruPushFront(cache_slot);
		slots[key] = cache_slot;
	}

	void DataCacheFlash::InsertWriteData(
		const stream_id_type stream_id,
		const FDPPlacementIdentifierType fdpPlacementIdentifier,
		const LPA_type lpn,
		const data_cache_content_type content,
		const data_timestamp_type timestamp,
		const page_status_type state_bitmap_of_write_sectors)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);

		if (slots.find(key) != slots.end()) {
			throw std::logic_error("Duplicate lpn insertion into data cache!!");
		}
		if (slots.size() >= capacity_in_pages) {
			throw std::logic_error("Data cache overfull!");
		}

		DataCacheSlotType* cache_slot = allocateSlot();
		cache_slot->LPA = lpn;
		cache_slot->Stream_id = stream_id;
		cache_slot->State_bitmap_of_existing_sectors = state_bitmap_of_write_sectors;
		cache_slot->Content = content;
		cache_slot->Timestamp = timestamp;
		cache_slot->fdpPlacementIdentifier = fdpPlacementIdentifier;
		cache_slot->Status = Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK;
		dirty_no_writeback_count_++;
		lruPushFront(cache_slot);
		dirtyPushFront(cache_slot);
		slots[key] = cache_slot;
	}

	void DataCacheFlash::UpdateReadData(const stream_id_type stream_id, const LPA_type lpn,
		const data_cache_content_type content, const data_timestamp_type timestamp,
		const page_status_type state_bitmap_of_read_sectors)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		DataCacheSlotType* slot = it->second;

		// A read fill must not turn a clean cache line into a dirty line or
		// disturb an existing writeback state. Only the cached contents and
		// recency information are updated here.
		slot->LPA = lpn;
		slot->State_bitmap_of_existing_sectors = state_bitmap_of_read_sectors;
		slot->Content = content;
		slot->Timestamp = timestamp;
		if (slot != lru_head_sentinel_.lru_next) {
			lruMoveToFront(slot);
		}
	}

	void DataCacheFlash::UpdateData(const stream_id_type stream_id, const LPA_type lpn, const data_cache_content_type content,
		const data_timestamp_type timestamp, const page_status_type state_bitmap_of_write_sectors)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		DataCacheSlotType* slot = it->second;

		if (slot->Status != Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
			dirty_no_writeback_count_++;
			dirtyPushFront(slot);
		} else if (slot->in_dirty_list) {
			if (slot != dirty_head_sentinel_.dirty_next) {
				dirtyMoveToFront(slot);
			}
		}

		slot->LPA = lpn;
		slot->State_bitmap_of_existing_sectors = state_bitmap_of_write_sectors;
		slot->Content = content;
		slot->Timestamp = timestamp;
		slot->Status = Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK;
		if (slot != lru_head_sentinel_.lru_next) {
			lruMoveToFront(slot);
		}
	}

	void DataCacheFlash::RemoveSlot(const stream_id_type stream_id, const LPA_type lpn)
	{
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		DataCacheSlotType* slot = it->second;

		if (slot->Status == Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
			dirty_no_writeback_count_--;
		}
		if (slot->in_dirty_list) {
			dirtyRemove(slot);
		}
		lruRemove(slot);
		deallocateSlot(slot);
		slots.erase(it);
	}

	void DataCacheFlash::RemoveSectorsOrSlot(const stream_id_type stream_id, const LPA_type lpn,
		const page_status_type sectors_to_remove)
	{
		/* A TRIM
		 * naming only SOME of a cached slot's sectors must not discard the
		 * slot's OTHER, un-named, still-valid sectors. Clearing exactly the
		 * named bits from the slot's own existing-sectors bitmap -- rather
		 * than unconditionally removing the whole slot, as the TRIM path
		 * used to -- correctly reduces to full removal when (and only when)
		 * every sector the slot actually holds is named (the common,
		 * whole-page case), and otherwise leaves the slot in place with a
		 * smaller bitmap, its remaining sectors' content/timestamp
		 * untouched. */
		LPA_type key = LPN_TO_UNIQUE_KEY(stream_id, lpn);
		auto it = slots.find(key);
		assert(it != slots.end());
		DataCacheSlotType* slot = it->second;
		slot->State_bitmap_of_existing_sectors &= ~sectors_to_remove;
		if (slot->State_bitmap_of_existing_sectors == 0) {
			RemoveSlot(stream_id, lpn);
		}
	}

	DataCacheSlotType DataCacheFlash::MarkOneDirtySlotForWriteback()
	{
		DataCacheSlotType result;
		result.Status = Cache_Slot_Status::EMPTY;

		if (dirty_head_sentinel_.dirty_next == &dirty_tail_sentinel_) {
			return result;
		}

		DataCacheSlotType* slot = dirty_tail_sentinel_.dirty_prev;
		assert(slot != &dirty_head_sentinel_);
		slot->Status = Cache_Slot_Status::DIRTY_FLASH_WRITEBACK;
		dirty_no_writeback_count_--;
		dirtyRemove(slot);
		result = *slot;
		return result;
	}
}
