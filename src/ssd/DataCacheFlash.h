#ifndef DATACACHEFLASH_H
#define DATACACHEFLASH_H

#include <queue>
#include <unordered_map>
#include <vector>
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "SSD_Defs.h"
#include "DataCacheManagerBase.h"
#include "NVMTransactionFlash.h"

namespace SSD_Components
{
	class NVMTransactionFlashWR;

	enum class Cache_Slot_Status { EMPTY, CLEAN, DIRTY_NO_FLASH_WRITEBACK, DIRTY_FLASH_WRITEBACK };
	struct DataCacheSlotType
	{
		unsigned long long State_bitmap_of_existing_sectors = 0;
		LPA_type LPA = 0;
		stream_id_type Stream_id = 0;
		data_cache_content_type Content = 0;
		data_timestamp_type Timestamp = 0;
		Cache_Slot_Status Status = Cache_Slot_Status::EMPTY;
		bool in_dirty_list = false;
		FDPPlacementIdentifierType fdpPlacementIdentifier{};

		DataCacheSlotType* lru_prev = nullptr;
		DataCacheSlotType* lru_next = nullptr;
		DataCacheSlotType* dirty_prev = nullptr;
		DataCacheSlotType* dirty_next = nullptr;
	};

	enum class Data_Cache_Simulation_Event_Type {
		MEMORY_READ_FOR_CACHE_EVICTION_FINISHED,
		MEMORY_WRITE_FOR_CACHE_FINISHED,
		MEMORY_READ_FOR_USERIO_FINISHED,
		MEMORY_WRITE_FOR_USERIO_FINISHED
	};

	struct MemoryTransferInfo
	{
		unsigned int Size_in_bytes = 0;
		void* Related_request = nullptr;
		Data_Cache_Simulation_Event_Type next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_CACHE_FINISHED;
		stream_id_type Stream_id = 0;
		/* Write-staging support: true routes this transfer through the SRAM
		 * write-staging channel/queue instead of the (unchanged, DRAM-only)
		 * channel every other MemoryTransferInfo use already goes through.
		 * Default false preserves every existing caller's behavior exactly. */
		bool IsSramTransfer = false;
		/* Write-staging data-transfer dependency: the transactions whose
		 * StagingTransferPending this specific transfer's completion must
		 * clear (see NVMTransactionFlashWR::StagingTransferPending's own
		 * comment). Owned by this MemoryTransferInfo; freed where the
		 * transfer-completion event itself is handled. Null for every
		 * existing caller, which this never affects. */
		std::vector<NVMTransactionFlashWR*>* StagedTransactions = nullptr;
	};

	class DataCacheFlash
	{
	public:
		DataCacheFlash(unsigned int capacity_in_pages = 0);
		~DataCacheFlash();
		bool Exists(const stream_id_type streamID, const LPA_type lpn);
		bool CheckFreeSlotAvailability();
		bool CheckFreeSlotAvailability(unsigned int no_of_slots);
		bool Empty();
		bool Full();
		DataCacheSlotType GetSlot(const stream_id_type stream_id, const LPA_type lpn);
		DataCacheSlotType EvictOneSlotLru();
		void ChangeSlotStatusToWriteback(const stream_id_type stream_id, const LPA_type lpn);
		void RemoveSlot(const stream_id_type stream_id, const LPA_type lpn);
		void RemoveSectorsOrSlot(const stream_id_type stream_id, const LPA_type lpn, const page_status_type sectors_to_remove);
		void InsertReadData(const stream_id_type stream_id, const LPA_type lpn, const data_cache_content_type content, const data_timestamp_type timestamp, const page_status_type state_bitmap_of_read_sectors);
		void InsertWriteData(const stream_id_type stream_id, const FDPPlacementIdentifierType fdpPlacementIdentifier, const LPA_type lpn, const data_cache_content_type content, const data_timestamp_type timestamp, const page_status_type state_bitmap_of_write_sectors);
		void UpdateReadData(const stream_id_type stream_id, const LPA_type lpn, const data_cache_content_type content, const data_timestamp_type timestamp, const page_status_type state_bitmap_of_read_sectors);
		void UpdateData(const stream_id_type stream_id, const LPA_type lpn, const data_cache_content_type content, const data_timestamp_type timestamp, const page_status_type state_bitmap_of_write_sectors);
		DataCacheSlotType MarkOneDirtySlotForWriteback();
		unsigned int GetDirtyNoWritebackCount() const { return dirty_no_writeback_count_; }
		unsigned int GetCapacity() const { return capacity_in_pages; }
		unsigned int GetOccupiedSlotCount() const { return static_cast<unsigned int>(slots.size()); }
	private:
		std::unordered_map<LPA_type, DataCacheSlotType*> slots;
		unsigned int capacity_in_pages;
		unsigned int dirty_no_writeback_count_ = 0;

		DataCacheSlotType lru_head_sentinel_;
		DataCacheSlotType lru_tail_sentinel_;
		DataCacheSlotType dirty_head_sentinel_;
		DataCacheSlotType dirty_tail_sentinel_;

		DataCacheSlotType* pool_ = nullptr;
		DataCacheSlotType* free_list_ = nullptr;

		void lruPushFront(DataCacheSlotType* node);
		void lruRemove(DataCacheSlotType* node);
		void lruMoveToFront(DataCacheSlotType* node);
		void dirtyPushFront(DataCacheSlotType* node);
		void dirtyRemove(DataCacheSlotType* node);
		void dirtyMoveToFront(DataCacheSlotType* node);
		DataCacheSlotType* allocateSlot();
		void deallocateSlot(DataCacheSlotType* node);
	};
}

#endif // !DATACACHEFLASH_H
