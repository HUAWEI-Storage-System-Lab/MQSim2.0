#include <stdexcept>
#include "../sim/Engine.h"
#include "../nvm_chip/NVM_Types.h"
#include "DataCacheManagerFlashSimple.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "FTL.h"
#include "TSUBase.h"
#include "AddressMappingUnitBase.h"

namespace SSD_Components
{
	DataCacheManagerFlashSimple::DataCacheManagerFlashSimple(const sim_object_id_type& id, HostInterfaceBase* host_interface, NVMFirmware* firmware, NVMPHYONFI* flash_controller,
		unsigned int total_capacity_in_bytes,
		unsigned int dram_row_size, unsigned int dram_data_rate, unsigned int dram_busrt_size, sim_time_type dram_tRCD, sim_time_type dram_tCL, sim_time_type dram_tRP,
		const std::vector<Caching_Mode>& caching_mode_per_input_stream, Cache_Sharing_Mode sharing_mode, unsigned int stream_count, unsigned int sector_no_per_page, unsigned int back_pressure_buffer_max_depth,
		double dirty_writeback_high_watermark, double dirty_writeback_low_watermark,
		unsigned int write_staging_sram_capacity_bytes, unsigned int write_staging_sram_bandwidth_MBps,
		unsigned int write_staging_dram_capacity_bytes)
		: DataCacheManagerBase(id, host_interface, firmware, dram_row_size, dram_data_rate, dram_busrt_size, dram_tRCD, dram_tCL, dram_tRP, caching_mode_per_input_stream, sharing_mode, stream_count),
		flash_controller(flash_controller), capacity_in_bytes(total_capacity_in_bytes), sector_no_per_page(sector_no_per_page),
		shared_cache(sharing_mode == Cache_Sharing_Mode::SHARED),
		back_pressure_buffer_max_depth(back_pressure_buffer_max_depth),
		dirty_writeback_high_watermark_(dirty_writeback_high_watermark), dirty_writeback_low_watermark_(dirty_writeback_low_watermark),
		write_staging_sram_capacity_bytes(write_staging_sram_capacity_bytes),
		write_staging_sram_bandwidth_MBps(write_staging_sram_bandwidth_MBps),
		write_staging_dram_capacity_bytes(write_staging_dram_capacity_bytes)
	{
		any_turned_off_stream = false;
		for (unsigned int i = 0; i < stream_count; i++) {
			if (caching_mode_per_input_stream[i] == Caching_Mode::TURNED_OFF) {
				any_turned_off_stream = true;
				break;
			}
		}

		unsigned int capacity_in_pages = capacity_in_bytes / (SECTOR_SIZE_IN_BYTE * sector_no_per_page);

		/* Zero-capacity policy (conditional, per the approved release decision):
		 * Data_Cache_Capacity=0 -- or a nonzero byte count that truncates to zero
		 * whole pages at this sector/page size, which is the same situation from
		 * this cache's own point of view -- is permitted ONLY when no stream
		 * actually reads or writes through the cache. A WRITE_CACHE stream with
		 * no usable slot is a configuration error, not a degenerate-but-valid
		 * one: it would either silently never cache anything it claims to, or
		 * (see CanAcceptMoreUserIO below) deadlock the whole device, since the
		 * backpressure gate it drives is checked at the host-interface fetch
		 * level regardless of which stream a given request belongs to. */
		bool any_write_cache_stream = false;
		for (unsigned int i = 0; i < stream_count; i++) {
			if (caching_mode_per_input_stream[i] == Caching_Mode::WRITE_CACHE) {
				any_write_cache_stream = true;
				break;
			}
		}
		if (capacity_in_pages == 0 && any_write_cache_stream) {
			PRINT_ERROR("Data_Cache_Capacity resolves to zero usable cache pages ("
				<< capacity_in_bytes << " bytes / " << (SECTOR_SIZE_IN_BYTE * sector_no_per_page)
				<< " bytes per page) but at least one stream has "
				"Device_Level_Data_Caching_Mode=WRITE_CACHE; increase Data_Cache_Capacity "
				"or set every stream's caching mode to TURNED_OFF (the only other mode the "
				"SIMPLE cache manager supports)")
		}

		switch (sharing_mode)
		{
		case Cache_Sharing_Mode::SHARED:
		{
			queue_count = 1;
			per_stream_cache = new DataCacheFlash*[stream_count];
			DataCacheFlash* shared_cache_instance = new DataCacheFlash(capacity_in_pages);
			for (unsigned int i = 0; i < stream_count; i++) {
				per_stream_cache[i] = shared_cache_instance;
			}
			back_pressure_buffer_depth = new unsigned int[1];
			back_pressure_buffer_depth[0] = 0;
			break;
		}
		case Cache_Sharing_Mode::EQUAL_PARTITIONING:
		{
			queue_count = stream_count;
			per_stream_cache = new DataCacheFlash*[stream_count];
			unsigned int pages_per_stream = capacity_in_pages / stream_count;
			/* Under equal partitioning every stream gets the SAME partition size
			 * regardless of its own caching mode (unchanged allocation
			 * semantics) -- but a WRITE_CACHE stream specifically needs its own
			 * partition to be usable; a TURNED_OFF stream's partition is
			 * harmless at zero since processNewUserRequest never touches it. */
			if (pages_per_stream == 0 && any_write_cache_stream) {
				PRINT_ERROR("Data_Cache_Capacity (" << capacity_in_pages << " pages) split equally "
					"across " << stream_count << " streams leaves zero usable pages per stream, "
					"and at least one stream has Device_Level_Data_Caching_Mode=WRITE_CACHE; "
					"increase Data_Cache_Capacity, reduce the stream count, or use "
					"Data_Cache_Sharing_Mode=SHARED")
			}
			for (unsigned int i = 0; i < stream_count; i++) {
				per_stream_cache[i] = new DataCacheFlash(pages_per_stream);
			}
			back_pressure_buffer_depth = new unsigned int[stream_count];
			for (unsigned int i = 0; i < stream_count; i++) {
				back_pressure_buffer_depth[i] = 0;
			}
			break;
		}
		default:
			throw std::invalid_argument("DataCacheManagerFlashSimple: unsupported Cache_Sharing_Mode");
		}
	}

	DataCacheManagerFlashSimple::~DataCacheManagerFlashSimple()
	{
		while (!dram_execution_queue.empty()) {
			delete dram_execution_queue.front();
			dram_execution_queue.pop();
		}

		if (shared_cache && stream_count > 0) {
			delete per_stream_cache[0];
		} else {
			for (unsigned int i = 0; i < stream_count; i++) {
				delete per_stream_cache[i];
			}
		}
		delete[] per_stream_cache;
		delete[] back_pressure_buffer_depth;
	}

	void DataCacheManagerFlashSimple::SetupTriggers()
	{
		DataCacheManagerBase::SetupTriggers();
		flash_controller->ConnectToTransactionServicedSignal(handleTransactionServicedSignalFromPHY, this);
	}

	void DataCacheManagerFlashSimple::tryBroadcastFreeSlotAvailableInCache(stream_id_type streamId)
	{
		if (wasUnderBackpressure && CanAcceptMoreUserIO()) {
			wasUnderBackpressure = false;
			BroadcastFreeSlotAvailableInCache(streamId);
		}
	}

	void DataCacheManagerFlashSimple::DoWarmup(std::vector<Utils::WorkloadStatistics*>)
	{
	}

	bool DataCacheManagerFlashSimple::CanAcceptMoreUserIO()
	{
		/* capacity_in_bytes == 0 is only reachable here when the constructor's
		 * own validation confirmed no stream uses WRITE_CACHE (otherwise
		 * construction itself would already have rejected the configuration) --
		 * in that case nothing ever occupies cache_occupied_bytes or
		 * back_pressure_buffer_depth, so the strict "<" comparison below would
		 * read 0 < 0, which is permanently false, and this is checked at the
		 * HOST-INTERFACE fetch level (HostInterfaceBase::CanAcceptMoreUserIO)
		 * regardless of which stream a given request belongs to -- so a
		 * genuinely unused, zero-byte cache would otherwise deadlock fetching
		 * for EVERY stream on the device, not merely the ones with no cache.
		 *
		 * Write staging is a SEPARATE capacity pool from the cache above (see
		 * write_staging_sram_capacity_bytes's own comment), so it is checked
		 * here too, even on this early-return path -- a device with every
		 * stream TURNED_OFF (capacity_in_bytes == 0 is forced in that case)
		 * is exactly the configuration write staging exists to gate. */
		if (capacity_in_bytes == 0) {
			bool result = !any_turned_off_stream || writeStagingHasRoomForOnePage();
			if (!result) {
				wasUnderBackpressure = true;
			}
			return result;
		}
		unsigned int cache_occupied_slots = per_stream_cache[0]->GetOccupiedSlotCount();
		if (!shared_cache) {
			for (unsigned int i = 1; i < stream_count; i++)
				cache_occupied_slots += per_stream_cache[i]->GetOccupiedSlotCount();
		}
		unsigned int cache_occupied_bytes = cache_occupied_slots * sector_no_per_page * SECTOR_SIZE_IN_BYTE;
		// Use in-flight writeback sectors (back_pressure) instead of tsu_sectors to avoid over-deferral.
		// tsu_sectors includes user reads and other TSU traffic that does not consume cache space.
		// back_pressure_buffer_depth tracks only cache writeback in flight, which is the correct limit.
		unsigned int back_pressure_sectors = 0;
		for (unsigned int q = 0; q < queue_count; q++)
			back_pressure_sectors += back_pressure_buffer_depth[q];
		bool result = (cache_occupied_bytes + back_pressure_sectors * SECTOR_SIZE_IN_BYTE) < capacity_in_bytes;

		if (result && any_turned_off_stream && !writeStagingHasRoomForOnePage()) {
			result = false;
		}

		if (!result)
			wasUnderBackpressure = true;

		return result;
	}

	void DataCacheManagerFlashSimple::PurgeCachedWriteIfPresent(stream_id_type stream_id, LPA_type lpa, page_status_type sectors_being_deallocated)
	{
		/* per_stream_cache[stream_id] is always the right cache
		 * object regardless of sharing mode: under SHARED, every index is
		 * populated with the SAME DataCacheFlash instance at construction
		 * time (see the constructor's own SHARED branch), so indexing by the
		 * actual stream_id -- rather than the `shared_cache ? 0 : stream_id`
		 * pattern used elsewhere in this file for an unrelated reason (that
		 * other code also touches back_pressure_buffer_depth, which is NOT
		 * replicated the same way) -- already resolves correctly here, where
		 * nothing else is touched. capacity_in_bytes == 0 means no stream
		 * uses WRITE_CACHE at all (see CanAcceptMoreUserIO's own comment),
		 * so there is nothing to purge in that configuration either.
		 *
		 * Only the TRIM's own named sectors are ever
		 * cleared (RemoveSectorsOrSlot), not the whole slot unconditionally
		 * -- see that method's own comment. */
		if (capacity_in_bytes == 0) {
			return;
		}
		DataCacheFlash* cache = per_stream_cache[stream_id];
		if (cache->Exists(stream_id, lpa)) {
			cache->RemoveSectorsOrSlot(stream_id, lpa, sectors_being_deallocated);
		}
	}

	void DataCacheManagerFlashSimple::processNewUserRequest(UserRequest* user_request)
	{
		if (user_request->transactionList.size() == 0) {
			return;
		}

		if (user_request->type == UserRequestType::READ) {
			switch (caching_mode_per_input_stream[user_request->streamId])
			{
			case Caching_Mode::TURNED_OFF:
				static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(user_request->transactionList);
				return;
			case Caching_Mode::WRITE_CACHE:
			{
				auto it = user_request->transactionList.begin();
				while (it != user_request->transactionList.end()) {
					NVMTransactionFlashRD* tr = static_cast<NVMTransactionFlashRD*>(*it);
					if (per_stream_cache[user_request->streamId]->Exists(tr->Stream_id, tr->LPA)) {
						page_status_type available_sectors_bitmap = per_stream_cache[user_request->streamId]->GetSlot(tr->Stream_id, tr->LPA).State_bitmap_of_existing_sectors & tr->read_sectors_bitmap;
						if (available_sectors_bitmap == tr->read_sectors_bitmap) {
							user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(tr->read_sectors_bitmap);
							delete tr;
							it = user_request->transactionList.erase(it);
						} else if (available_sectors_bitmap != 0) {
							user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(available_sectors_bitmap);
							tr->read_sectors_bitmap &= ~available_sectors_bitmap;
							tr->dataAndMetadataSizeInByte -= count_sector_no_from_status_bitmap(available_sectors_bitmap) * SECTOR_SIZE_IN_BYTE;
							++it;
						} else {
							++it;
						}
					} else {
						++it;
					}
				}
				if (user_request->sectorsServicedInCache > 0) {
					MemoryTransferInfo* transfer_info = new MemoryTransferInfo;
					transfer_info->Size_in_bytes = user_request->sectorsServicedInCache * SECTOR_SIZE_IN_BYTE;
					transfer_info->Related_request = user_request;
					transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_USERIO_FINISHED;
					transfer_info->Stream_id = user_request->streamId;
					serviceDramAccessRequest(transfer_info);
				}
				if (user_request->transactionList.size() > 0) {
					static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(user_request->transactionList);
				}
				return;
			}
			default:
				PRINT_ERROR("The specified caching mode is not supported in simple cache manager!")
			}
		} else {
			switch (caching_mode_per_input_stream[user_request->streamId])
			{
			case Caching_Mode::TURNED_OFF:
			{
				/* Write staging: a write is acknowledged once its data has
				 * been transferred into finite SRAM (optionally spilling to
				 * finite DRAM), not immediately -- see
				 * write_staging_sram_capacity_bytes's own comment. Dispatch
				 * (AssignPpaAndDispatch, below) stays unconditional and
				 * immediate exactly as before: capacity gates only the ACK
				 * timing, never whether/when a transaction gets its PPA, so
				 * read-after-write correctness is unaffected by this feature.
				 *
				 * Reservation is per-transaction (SRAM-first, DRAM overflow)
				 * so physical completion, which fires one transaction at a
				 * time, can release exactly what that transaction reserved.
				 *
				 * CanAcceptMoreUserIO only ever gates FETCHING the
				 * next request to require room for one page -- a request
				 * whose own total exceeds what was actually free at that
				 * moment used to be let through anyway (soft overflow,
				 * charged to DRAM if configured, SRAM otherwise), which
				 * could push either counter past its configured capacity,
				 * violating the approved finite-resource model.
				 *
				 * This admits as many LEADING transactions, in order, as
				 * currently fit -- true segmented admission, not
				 * all-or-nothing. Confirmed necessary, not merely a nicer
				 * alternative: an earlier all-or-nothing version of this
				 * fix (defer the WHOLE request untouched if ANY transaction
				 * does not fit yet) deadlocked outright on a single request
				 * whose own total size exceeds the entire configured
				 * capacity -- reachable directly with Example 06's own ZNS
				 * zone-fill workload (one HostIORequest spanning far more
				 * pages than one staging buffer's worth), since nothing
				 * else was ever in flight to complete and trigger a retry
				 * of a request parked whole. Whatever does not fit THIS
				 * pass is left in user_request->transactionList (nothing
				 * reserved or dispatched for it yet) and the request is
				 * parked in deferred_write_requests_; its own first
				 * admitted chunk's later completion is what retries it
				 * (see retryDeferredWriteRequests), so forward progress
				 * does not depend on any other request existing.
				 *
				 * A single transaction's own size exceeding BOTH configured
				 * capacities outright is a separate, genuine configuration
				 * defect no amount of admission passes can ever fix (the
				 * staging capacity was configured smaller than one page):
				 * rejected explicitly, before touching anything. */
				unsigned int sram_bytes_total = 0;
				unsigned int dram_bytes_total = 0;
				std::vector<NVMTransactionFlashWR*>* sram_transactions = new std::vector<NVMTransactionFlashWR*>;
				std::vector<NVMTransactionFlashWR*>* dram_transactions = new std::vector<NVMTransactionFlashWR*>;
				std::list<NVMTransaction*> dispatch_now;

				auto it = user_request->transactionList.begin();
				while (it != user_request->transactionList.end()) {
					NVMTransactionFlashWR* tr = static_cast<NVMTransactionFlashWR*>(*it);
					unsigned int bytes = tr->dataAndMetadataSizeInByte;
					if (bytes > write_staging_sram_capacity_bytes
						&& (write_staging_dram_capacity_bytes == 0 || bytes > write_staging_dram_capacity_bytes)) {
						PRINT_ERROR("DataCacheManagerFlashSimple: a single write-staging transfer of "
							<< bytes << " bytes cannot be staged -- it exceeds both the configured SRAM "
							<< "capacity (" << write_staging_sram_capacity_bytes << " bytes) and the "
							<< "configured DRAM overflow capacity (" << write_staging_dram_capacity_bytes
							<< " bytes). Configure Write_Staging_SRAM_Capacity (and/or "
							<< "Write_Staging_DRAM_Capacity) to be at least as large as one page; this is "
							<< "a configuration defect, not a transient load spike.")
					}
					bool use_dram;
					if (!stagingFits(bytes, staging_sram_occupied_bytes, staging_dram_occupied_bytes, use_dram)) {
						break; // stop admitting further transactions; preserves order
					}
					staging_pool_of_transaction[tr] = use_dram;
					/* Gates TSUBase::transactionIsReady until this transaction's
					 * own transfer-completion event (below) clears it -- the
					 * physical-completion ordering fix this task's own section 1
					 * establishes was needed: AssignPpaAndDispatch (below) still
					 * dispatches immediately for addressing purposes, but the TSU
					 * will not actually issue a NAND command for this transaction
					 * while this flag is set, so physical programming cannot
					 * complete before the modeled transfer that must precede it. */
					tr->StagingTransferPending = true;
					if (use_dram) {
						staging_dram_occupied_bytes += bytes;
						dram_bytes_total += bytes;
						dram_transactions->push_back(tr);
					} else {
						staging_sram_occupied_bytes += bytes;
						sram_bytes_total += bytes;
						sram_transactions->push_back(tr);
					}
					dispatch_now.push_back(*it);
					it = user_request->transactionList.erase(it);
				}

				if (!dispatch_now.empty()) {
					static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(dispatch_now);
				}

				if (!user_request->transactionList.empty()) {
					// Something remains unadmitted this pass -- park for retry
					// once this pass's own admitted chunk (if any) completes
					// and releases capacity, or once something else does.
					deferred_write_requests_.push(user_request);
				}

				if (sram_bytes_total > 0) {
					user_request->sectorsServicedInCache += sram_bytes_total / SECTOR_SIZE_IN_BYTE;
					MemoryTransferInfo* sram_transfer_info = new MemoryTransferInfo;
					sram_transfer_info->Size_in_bytes = sram_bytes_total;
					sram_transfer_info->Related_request = user_request;
					sram_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED;
					sram_transfer_info->Stream_id = user_request->streamId;
					sram_transfer_info->IsSramTransfer = true;
					sram_transfer_info->StagedTransactions = sram_transactions;
					serviceSramAccessRequest(sram_transfer_info);
				} else {
					delete sram_transactions;
				}
				if (dram_bytes_total > 0) {
					user_request->sectorsServicedInCache += dram_bytes_total / SECTOR_SIZE_IN_BYTE;
					MemoryTransferInfo* dram_transfer_info = new MemoryTransferInfo;
					dram_transfer_info->Size_in_bytes = dram_bytes_total;
					dram_transfer_info->Related_request = user_request;
					dram_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED;
					dram_transfer_info->Stream_id = user_request->streamId;
					dram_transfer_info->StagedTransactions = dram_transactions;
					serviceDramAccessRequest(dram_transfer_info);
				} else {
					delete dram_transactions;
				}
				if (isUserRequestFinished(user_request)) {
					broadcastUserRequestServicedSignal(user_request);
				}
				return;
			}
			case Caching_Mode::WRITE_CACHE:
				writeToDestageBuffer(user_request);
				return;
			default:
				PRINT_ERROR("The specified caching mode is not supported in simple cache manager!")
			}
		}
	}

	void DataCacheManagerFlashSimple::retryDeferredWriteRequests()
	{
		/* Only ever the FRONT request, and only one retry attempt per release.
		 * Skipping past it to try a later, possibly-smaller arrival would let
		 * that later request cut ahead of an earlier one still parked here.
		 * Reprocessing re-enters processNewUserRequest's own TURNED_OFF
		 * branch from the top, which admits as much of `next`'s own
		 * (possibly already-partially-admitted) remaining transactionList as
		 * fits now and pushes it right back onto this same queue, in the same
		 * position, if anything is still left over -- the identical admission
		 * logic a freshly-arrived request uses, not a second,
		 * independently-maintained copy of it. */
		if (deferred_write_requests_.empty()) {
			return;
		}
		UserRequest* next = deferred_write_requests_.front();
		deferred_write_requests_.pop();
		processNewUserRequest(next);
	}

	void DataCacheManagerFlashSimple::writeToDestageBuffer(UserRequest* user_request)
	{
		int queue_id = shared_cache ? 0 : static_cast<int>(user_request->streamId);
		DataCacheFlash* cache = per_stream_cache[user_request->streamId];

		unsigned int cache_eviction_read_size_in_sectors = 0;
		unsigned int dram_write_size_in_sectors = 0;
		std::list<NVMTransaction*>* evicted_cache_slots = new std::list<NVMTransaction*>;
		auto it = user_request->transactionList.begin();

		while (it != user_request->transactionList.end()) {
			NVMTransactionFlashWR* tr = static_cast<NVMTransactionFlashWR*>(*it);

			if (cache->Exists(tr->Stream_id, tr->LPA)) {
				DataCacheSlotType slot = cache->GetSlot(tr->Stream_id, tr->LPA);
				sim_time_type timestamp = slot.Timestamp;
				NVM::memory_content_type content = slot.Content;
				if (tr->DataTimeStamp > timestamp) {
					timestamp = tr->DataTimeStamp;
					content = tr->Content;
				}
				cache->UpdateData(tr->Stream_id, tr->LPA, content, timestamp, tr->write_sectors_bitmap | slot.State_bitmap_of_existing_sectors);
			} else {
				if (!cache->CheckFreeSlotAvailability()) {
					DataCacheSlotType evicted_slot = cache->EvictOneSlotLru();
					if (evicted_slot.Status == Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
						evicted_cache_slots->push_back(new NVMTransactionFlashWR(
							Transaction_Source_Type::CACHE,
							evicted_slot.Stream_id,
							count_sector_no_from_status_bitmap(evicted_slot.State_bitmap_of_existing_sectors) * SECTOR_SIZE_IN_BYTE,
							evicted_slot.LPA,
							nullptr,
							IOFlowPriorityClass::URGENT,
							evicted_slot.fdpPlacementIdentifier,
							evicted_slot.Content,
							evicted_slot.State_bitmap_of_existing_sectors,
							evicted_slot.Timestamp));
						cache_eviction_read_size_in_sectors += count_sector_no_from_status_bitmap(evicted_slot.State_bitmap_of_existing_sectors);
					}
				}
				cache->InsertWriteData(tr->Stream_id, tr->fdpPlacementIdentifier, tr->LPA, tr->Content, tr->DataTimeStamp, tr->write_sectors_bitmap);
			}

			dram_write_size_in_sectors += count_sector_no_from_status_bitmap(tr->write_sectors_bitmap);
			delete tr;
			it = user_request->transactionList.erase(it);
		}

		user_request->sectorsServicedInCache += dram_write_size_in_sectors;

		if (evicted_cache_slots->size() > 0) {
			cache_eviction_read_size_in_sectors = 0;
			for (auto* evTr : *evicted_cache_slots) {
				cache_eviction_read_size_in_sectors += count_sector_no_from_status_bitmap(
					static_cast<NVMTransactionFlashWR*>(evTr)->write_sectors_bitmap);
			}
			back_pressure_buffer_depth[queue_id] += cache_eviction_read_size_in_sectors;
			MemoryTransferInfo* read_transfer_info = new MemoryTransferInfo;
			read_transfer_info->Size_in_bytes = cache_eviction_read_size_in_sectors * SECTOR_SIZE_IN_BYTE;
			read_transfer_info->Related_request = evicted_cache_slots;
			read_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED;
			read_transfer_info->Stream_id = user_request->streamId;
			serviceDramAccessRequest(read_transfer_info);
		} else {
			delete evicted_cache_slots;
		}

		if (dram_write_size_in_sectors > 0) {
			MemoryTransferInfo* write_transfer_info = new MemoryTransferInfo;
			write_transfer_info->Size_in_bytes = dram_write_size_in_sectors * SECTOR_SIZE_IN_BYTE;
			write_transfer_info->Related_request = user_request;
			write_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED;
			write_transfer_info->Stream_id = user_request->streamId;
			serviceDramAccessRequest(write_transfer_info);
		}

		for (unsigned int q = 0; q < queue_count; q++) {
			triggerProactiveWriteback(static_cast<int>(q));
		}
	}

	void DataCacheManagerFlashSimple::handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction)
	{
		DataCacheManagerFlashSimple* self = static_cast<DataCacheManagerFlashSimple*>(context);
		if (transaction->source != Transaction_Source_Type::USERIO && transaction->source != Transaction_Source_Type::CACHE) {
			return;
		}

		if (transaction->source == Transaction_Source_Type::USERIO) {
			self->broadcastUserMemoryTransactionServicedSignal(transaction);
		}

		if (transaction->type == Transaction_Type::READ) {
			if (static_cast<NVMTransactionFlashRD*>(transaction)->RelatedWrite != nullptr) {
				static_cast<NVMTransactionFlashRD*>(transaction)->RelatedWrite->RelatedRead = nullptr;
				return;
			}
			switch (self->caching_mode_per_input_stream[transaction->Stream_id])
			{
			case Caching_Mode::TURNED_OFF:
			case Caching_Mode::WRITE_CACHE:
				transaction->userIORequest->transactionList.remove(transaction);
				if (self->isUserRequestFinished(transaction->userIORequest)) {
					self->broadcastUserRequestServicedSignal(transaction->userIORequest);
				}
				break;
			default:
				PRINT_ERROR("The specified caching mode is not supported in simple cache manager!")
			}
		} else {
			switch (self->caching_mode_per_input_stream[transaction->Stream_id])
			{
			case Caching_Mode::TURNED_OFF:
			{
				/* The write request has already been acknowledged (at staging
				 * transfer-time, see processNewUserRequest's TURNED_OFF write
				 * branch) -- physical completion's only remaining job is to
				 * release the write-staging bytes this transaction reserved,
				 * and let any admission backpressure that reservation caused
				 * resume. */
				NVMTransactionFlashWR* tr = static_cast<NVMTransactionFlashWR*>(transaction);
				auto it = self->staging_pool_of_transaction.find(tr);
				if (it != self->staging_pool_of_transaction.end()) {
					unsigned int bytes = tr->dataAndMetadataSizeInByte;
					if (it->second) {
						self->staging_dram_occupied_bytes = (self->staging_dram_occupied_bytes >= bytes)
							? self->staging_dram_occupied_bytes - bytes : 0;
					} else {
						self->staging_sram_occupied_bytes = (self->staging_sram_occupied_bytes >= bytes)
							? self->staging_sram_occupied_bytes - bytes : 0;
					}
					self->staging_pool_of_transaction.erase(it);
				}
				self->tryBroadcastFreeSlotAvailableInCache(transaction->Stream_id);
				self->retryDeferredWriteRequests();
				break;
			}
			case Caching_Mode::WRITE_CACHE:
			{
				int queue_id = self->shared_cache ? 0 : static_cast<int>(transaction->Stream_id);

				unsigned int sectors_freed = transaction->dataAndMetadataSizeInByte / SECTOR_SIZE_IN_BYTE
					+ (transaction->dataAndMetadataSizeInByte % SECTOR_SIZE_IN_BYTE == 0 ? 0 : 1);
				if (self->back_pressure_buffer_depth[queue_id] >= sectors_freed) {
					self->back_pressure_buffer_depth[queue_id] -= sectors_freed;
				} else {
					self->back_pressure_buffer_depth[queue_id] = 0;
				}

				DataCacheFlash* cache = self->per_stream_cache[transaction->Stream_id];
				if (cache->Exists(transaction->Stream_id, static_cast<NVMTransactionFlashWR*>(transaction)->LPA)) {
					DataCacheSlotType slot = cache->GetSlot(transaction->Stream_id, static_cast<NVMTransactionFlashWR*>(transaction)->LPA);
					if (static_cast<NVMTransactionFlashWR*>(transaction)->DataTimeStamp >= slot.Timestamp) {
						cache->RemoveSlot(transaction->Stream_id, static_cast<NVMTransactionFlashWR*>(transaction)->LPA);
					}
				}

				for (unsigned int q = 0; q < self->queue_count; q++) {
					self->triggerProactiveWriteback(q);
				}
				self->tryBroadcastFreeSlotAvailableInCache(transaction->Stream_id);
				break;
			}
			default:
				PRINT_ERROR("The specified caching mode is not supported in simple cache manager!")
			}
		}
	}

	void DataCacheManagerFlashSimple::triggerProactiveWriteback(unsigned int queue_id)
	{
		DataCacheFlash* cache = per_stream_cache[queue_id];
		unsigned int capacity = cache->GetCapacity();
		if (capacity == 0)
		{
			PRINT_MESSAGE("The cache capacity is set to zero for queue ID " << queue_id << "!");
			return;
		}

		unsigned int high_threshold = static_cast<unsigned int>(capacity * dirty_writeback_high_watermark_);
		unsigned int low_threshold = static_cast<unsigned int>(capacity * dirty_writeback_low_watermark_);

		if (cache->GetDirtyNoWritebackCount() <= high_threshold) {
			return;
		}

		std::list<NVMTransaction*> writeback_batch;
		unsigned int writeback_sectors = 0;

		//The low_threshold may not be in effect if the back_pressure_buffer_max_depth is low, but we keep it for reliability
		while (cache->GetDirtyNoWritebackCount() > low_threshold
			&& back_pressure_buffer_depth[queue_id] + writeback_sectors <= back_pressure_buffer_max_depth) {
			DataCacheSlotType slot = cache->MarkOneDirtySlotForWriteback();
			if (slot.Status == Cache_Slot_Status::EMPTY) {
				break;
			}
			unsigned int slot_sectors = count_sector_no_from_status_bitmap(slot.State_bitmap_of_existing_sectors);
			writeback_sectors += slot_sectors;
			writeback_batch.push_back(new NVMTransactionFlashWR(
				Transaction_Source_Type::CACHE,
				slot.Stream_id,
				slot_sectors * SECTOR_SIZE_IN_BYTE,
				slot.LPA,
				nullptr,
				IOFlowPriorityClass::LOW,
				slot.fdpPlacementIdentifier,
				slot.Content,
				slot.State_bitmap_of_existing_sectors,
				slot.Timestamp));
		}

		if (writeback_batch.size() > 0) {
			back_pressure_buffer_depth[queue_id] += writeback_sectors;

			MemoryTransferInfo* read_transfer_info = new MemoryTransferInfo;
			read_transfer_info->Size_in_bytes = writeback_sectors * SECTOR_SIZE_IN_BYTE;
			std::list<NVMTransaction*>* batch_list = new std::list<NVMTransaction*>(std::move(writeback_batch));
			read_transfer_info->Related_request = batch_list;
			read_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED;
			read_transfer_info->Stream_id = static_cast<NVMTransactionFlashWR*>(batch_list->front())->Stream_id;
			serviceDramAccessRequest(read_transfer_info);
		}
	}

	void DataCacheManagerFlashSimple::serviceDramAccessRequest(MemoryTransferInfo* request_info)
	{
		if (memory_channel_is_busy) {
			dram_execution_queue.push(request_info);
		} else {
			Simulator->RegisterSimEvent(Simulator->Time() + Utils::EstimateDramAccessTime(request_info->Size_in_bytes, dram_row_size,
				dram_busrt_size, dram_burst_transfer_time_ddr, dram_tRCD, dram_tCL, dram_tRP),
				this, request_info, static_cast<int>(request_info->next_event_type));
			memory_channel_is_busy = true;
		}
	}

	sim_time_type DataCacheManagerFlashSimple::estimateSramTransferTime(unsigned int bytes) const
	{
		/* Deliberately simple: bandwidth-only, no row/bank/refresh timing --
		 * see this task's own "do not implement sophisticated memory
		 * scheduling, bank-level timing" restriction. The existing DRAM
		 * model (Utils::EstimateDramAccessTime, used unchanged for the DRAM
		 * staging path below) is reused as-is rather than simplified. */
		return (sim_time_type)((double)bytes * ONE_SECOND / ((double)write_staging_sram_bandwidth_MBps * 1000000.0));
	}

	void DataCacheManagerFlashSimple::serviceSramAccessRequest(MemoryTransferInfo* request_info)
	{
		if (sram_channel_is_busy) {
			sram_execution_queue.push(request_info);
		} else {
			Simulator->RegisterSimEvent(Simulator->Time() + estimateSramTransferTime(request_info->Size_in_bytes),
				this, request_info, static_cast<int>(request_info->next_event_type));
			sram_channel_is_busy = true;
		}
	}

	bool DataCacheManagerFlashSimple::stagingFits(unsigned int bytes, unsigned int sram_used, unsigned int dram_used, bool& use_dram) const
	{
		if (sram_used + bytes <= write_staging_sram_capacity_bytes) {
			use_dram = false;
			return true;
		}
		if (write_staging_dram_capacity_bytes > 0 && dram_used + bytes <= write_staging_dram_capacity_bytes) {
			use_dram = true;
			return true;
		}
		return false;
	}

	bool DataCacheManagerFlashSimple::writeStagingHasRoomForOnePage() const
	{
		unsigned int page_bytes = sector_no_per_page * SECTOR_SIZE_IN_BYTE;
		if (staging_sram_occupied_bytes + page_bytes <= write_staging_sram_capacity_bytes) {
			return true;
		}
		if (write_staging_dram_capacity_bytes > 0
			&& staging_dram_occupied_bytes + page_bytes <= write_staging_dram_capacity_bytes) {
			return true;
		}
		return false;
	}

	void DataCacheManagerFlashSimple::ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev)
	{
		Data_Cache_Simulation_Event_Type eventType = static_cast<Data_Cache_Simulation_Event_Type>(ev->Type);

		MemoryTransferInfo* transfer_inf = static_cast<MemoryTransferInfo*>(ev->Parameters);
		switch (eventType)
		{
		case Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_USERIO_FINISHED:
		case Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED:
			static_cast<UserRequest*>(transfer_inf->Related_request)->sectorsServicedInCache -= transfer_inf->Size_in_bytes / SECTOR_SIZE_IN_BYTE;
			if (isUserRequestFinished(static_cast<UserRequest*>(transfer_inf->Related_request))) {
				broadcastUserRequestServicedSignal(static_cast<UserRequest*>(transfer_inf->Related_request));
			}
			break;
		case Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED:
			static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(*static_cast<std::list<NVMTransaction*>*>(transfer_inf->Related_request));
			delete static_cast<std::list<NVMTransaction*>*>(transfer_inf->Related_request);
			break;
		case Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_CACHE_FINISHED:
			break;
		}

		if (transfer_inf->StagedTransactions != nullptr) {
			/* The modeled data transfer these transactions were waiting on has
			 * now completed -- see StagingTransferPending's own comment. This
			 * only ever clears a flag this same write-staging mechanism set;
			 * nothing else touches it. */
			for (NVMTransactionFlashWR* tr : *transfer_inf->StagedTransactions) {
				tr->StagingTransferPending = false;
			}
			delete transfer_inf->StagedTransactions;
			/* Clearing the flag makes these transactions ready, but nothing
			 * else observes that by itself: the TSU's own scheduling is
			 * driven by explicit triggers (a new submission, a channel/chip
			 * idle signal) -- never by this cache manager's internal
			 * timers, and Schedule() itself only processes transactions
			 * freshly submitted via PrepareForTransactionSubmit/
			 * SubmitTransaction, which none of these are. Without this
			 * call, a transaction that just became ready here can sit
			 * forever if nothing else happens to re-trigger scheduling for
			 * its chip -- confirmed reproducible (a genuine deadlock, not a
			 * hypothetical one) before this call was added, under a small
			 * staging capacity with little other device activity. */
			static_cast<FTL*>(nvm_firmware)->TSU->RetryPendingTransactions();
		}

		bool was_sram_transfer = transfer_inf->IsSramTransfer;
		delete transfer_inf;

		if (was_sram_transfer) {
			sram_channel_is_busy = false;
			if (!sram_execution_queue.empty()) {
				MemoryTransferInfo* next_transfer = sram_execution_queue.front();
				sram_execution_queue.pop();
				Simulator->RegisterSimEvent(Simulator->Time() + estimateSramTransferTime(next_transfer->Size_in_bytes),
					this, next_transfer, static_cast<int>(next_transfer->next_event_type));
				sram_channel_is_busy = true;
			}
			return;
		}

		memory_channel_is_busy = false;

		if (!dram_execution_queue.empty()) {
			MemoryTransferInfo* next_transfer = dram_execution_queue.front();
			dram_execution_queue.pop();
			Simulator->RegisterSimEvent(Simulator->Time() + Utils::EstimateDramAccessTime(next_transfer->Size_in_bytes, dram_row_size, dram_busrt_size,
				dram_burst_transfer_time_ddr, dram_tRCD, dram_tCL, dram_tRP),
				this, next_transfer, static_cast<int>(next_transfer->next_event_type));
			memory_channel_is_busy = true;
		}
	}
}
