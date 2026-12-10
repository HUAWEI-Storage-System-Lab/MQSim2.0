#include <stdexcept>
#include "../sim/Engine.h"
#include "../nvm_chip/NVM_Types.h"
#include "DataCacheManagerFlashAdvanced.h"
#include "NVMTransactionFlashRD.h"
#include "NVMTransactionFlashWR.h"
#include "FTL.h"
#include "AddressMappingUnitBase.h"
#include "TSUBase.h"

namespace SSD_Components
{
	DataCacheManagerFlashAdvanced::DataCacheManagerFlashAdvanced(const sim_object_id_type& id,
		HostInterfaceBase* host_interface,
		NVMFirmware* firmware,
		NVMPHYONFI* flash_controller,
		unsigned int total_capacity_in_bytes,
		unsigned int dram_row_size,
		unsigned int dram_data_rate,
		unsigned int dram_busrt_size,
		sim_time_type dram_tRCD,
		sim_time_type dram_tCL,
		sim_time_type dram_tRP,
		const std::vector<Caching_Mode>& caching_mode_per_input_stream,
		Cache_Sharing_Mode sharing_mode,
		unsigned int stream_count,
		unsigned int sector_no_per_page,
		unsigned int back_pressure_buffer_max_depth,
		double dirty_writeback_high_watermark,
		double dirty_writeback_low_watermark)
		: DataCacheManagerBase(id, 
			host_interface,
			firmware,
			dram_row_size,
			dram_data_rate,
			dram_busrt_size,
			dram_tRCD,
			dram_tCL,
			dram_tRP,
			caching_mode_per_input_stream,
			sharing_mode,
			stream_count),
		  flash_controller(flash_controller),
		  capacity_in_bytes(total_capacity_in_bytes),
		  sector_no_per_page(sector_no_per_page),
		  memory_channel_is_busy(false),
		  dram_execution_list_turn(0),
		  back_pressure_buffer_max_depth(back_pressure_buffer_max_depth),
		  dirty_writeback_high_watermark_(dirty_writeback_high_watermark),
		  dirty_writeback_low_watermark_(dirty_writeback_low_watermark)
	{
		capacity_in_pages = capacity_in_bytes / (SECTOR_SIZE_IN_BYTE * sector_no_per_page);
		unsigned int queue_count = 0;
		switch (sharing_mode)
		{
			case SSD_Components::Cache_Sharing_Mode::SHARED:
			{
				DataCacheFlash* sharedCache = new DataCacheFlash(capacity_in_pages);
				per_stream_cache = new DataCacheFlash*[stream_count];
				for (unsigned int i = 0; i < stream_count; i++) {
					per_stream_cache[i] = sharedCache;
				}
				queue_count = 1;
				dram_execution_queue = new std::queue<MemoryTransferInfo*>[1];
				this->back_pressure_buffer_depth = new unsigned int[1];
				this->back_pressure_buffer_depth[0] = 0;
				shared_dram_request_queue = true;
				break; 
			}
			case SSD_Components::Cache_Sharing_Mode::EQUAL_PARTITIONING:
				per_stream_cache = new DataCacheFlash*[stream_count];
				for (unsigned int i = 0; i < stream_count; i++) {
					per_stream_cache[i] = new DataCacheFlash(capacity_in_pages / stream_count);
				}
				queue_count = stream_count;
				dram_execution_queue = new std::queue<MemoryTransferInfo*>[stream_count];
				this->back_pressure_buffer_depth = new unsigned int[stream_count];
				for (unsigned int i = 0; i < stream_count; i++) {
					this->back_pressure_buffer_depth[i] = 0;
				}
				shared_dram_request_queue = false;
				break;
			default:
				break;
		}

		deferred_writeback_queue_ = new std::list<NVMTransaction*>[queue_count];
		bloom_filter = new std::unordered_set<LPA_type>[stream_count];
	}
	
	DataCacheManagerFlashAdvanced::~DataCacheManagerFlashAdvanced()
	{
		switch (sharing_mode)
		{
			case SSD_Components::Cache_Sharing_Mode::SHARED:
			{
				delete[] back_pressure_buffer_depth;
				delete per_stream_cache[0];
				while (dram_execution_queue[0].size()) {
					delete dram_execution_queue[0].front();
					dram_execution_queue[0].pop();
				}
				for (auto* tr : deferred_writeback_queue_[0]) {
					delete tr;
				}
				break;
			}
			case SSD_Components::Cache_Sharing_Mode::EQUAL_PARTITIONING:
			{
				delete[] back_pressure_buffer_depth;
				for (unsigned int i = 0; i < stream_count; i++) {
					delete per_stream_cache[i];
					while (dram_execution_queue[i].size()) {
						delete dram_execution_queue[i].front();
						dram_execution_queue[i].pop();
					}
					for (auto* tr : deferred_writeback_queue_[i]) {
						delete tr;
					}
				}
				break;
			}
			default:
				break;
		}
		
		delete[] per_stream_cache;
		delete[] dram_execution_queue;
		delete[] deferred_writeback_queue_;
		delete[] bloom_filter;
	}

	void DataCacheManagerFlashAdvanced::SetupTriggers()
	{
		DataCacheManagerBase::SetupTriggers();
		flash_controller->ConnectToTransactionServicedSignal(handleTransactionServicedSignalFromPHY, this);
	}

	void DataCacheManagerFlashAdvanced::tryBroadcastFreeSlotAvailableInCache(stream_id_type streamId)
	{
		if (wasUnderBackpressure && CanAcceptMoreUserIO()) {
			wasUnderBackpressure = false;
			BroadcastFreeSlotAvailableInCache(streamId);
		}
	}

	bool DataCacheManagerFlashAdvanced::CanAcceptMoreUserIO()
	{
		unsigned int occupied_slots = 0;
		if (shared_dram_request_queue && stream_count > 0) {
			occupied_slots = per_stream_cache[0]->GetOccupiedSlotCount();
		} else {
			for (unsigned int i = 0; i < stream_count; i++) {
				occupied_slots += per_stream_cache[i]->GetOccupiedSlotCount();
			}
		}
		unsigned int cache_occupied_bytes = occupied_slots * sector_no_per_page * SECTOR_SIZE_IN_BYTE;

		unsigned int tsu_sectors = static_cast<FTL*>(nvm_firmware)->TSU->GetTotalUserQueueDepthInSectors();

		bool result = (cache_occupied_bytes + tsu_sectors * SECTOR_SIZE_IN_BYTE) < capacity_in_bytes;
		if (!result)
			wasUnderBackpressure = true;

		return result;
	}

	void DataCacheManagerFlashAdvanced::PurgeCachedWriteIfPresent(stream_id_type stream_id, LPA_type lpa, page_status_type sectors_being_deallocated)
	{
		/* See DataCacheManagerFlashSimple's own twin of this method,
		 * and DataCacheManagerBase::PurgeCachedWriteIfPresent's own comment.
		 * per_stream_cache[stream_id] is always the right object here too --
		 * this class's own constructor replicates the same shared instance
		 * across every index for Cache_Sharing_Mode::SHARED, exactly like
		 * FlashSimple's does.
		 *
		 * Only the TRIM's own named sectors are ever
		 * cleared (RemoveSectorsOrSlot), not the whole slot unconditionally
		 * -- see that method's own comment. */
		if (stream_id >= stream_count || per_stream_cache[stream_id] == nullptr) {
			return;
		}
		DataCacheFlash* cache = per_stream_cache[stream_id];
		if (cache->Exists(stream_id, lpa)) {
			cache->RemoveSectorsOrSlot(stream_id, lpa, sectors_being_deallocated);
		}
	}

	void DataCacheManagerFlashAdvanced::DoWarmup(std::vector<Utils::WorkloadStatistics*> workload_stats)
	{
		switch (sharing_mode) {
			case Cache_Sharing_Mode::SHARED:
				//Estimate read arrival and write arrival rate
				//Estimate the queue length based on the arrival rate
				for (auto &stat : workload_stats) {
					switch (caching_mode_per_input_stream[stat->Stream_id]) {
						case Caching_Mode::TURNED_OFF:
							break;
						case Caching_Mode::READ_CACHE:
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
							} else {
							}
							break;
						case Caching_Mode::WRITE_CACHE:
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
								switch (stat->Address_distribution_type)
								{
								case Utils::Address_Distribution_Type::STREAMING:
									break;
								case Utils::Address_Distribution_Type::RANDOM_HOTCOLD:
									break;
								case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
									break;
								case Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM:
									// Exhaustiveness only -- every case here is a no-op stub.
									break;
								}
							} else {
							}
							break;
						case Caching_Mode::WRITE_READ_CACHE:
							//Put items on cache based on the accessed addresses
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
							} else {
							}
							break;
					}
				}
				break;
			case Cache_Sharing_Mode::EQUAL_PARTITIONING:
				for (auto &stat : workload_stats) {
					switch (caching_mode_per_input_stream[stat->Stream_id])
					{
						case Caching_Mode::TURNED_OFF:
							break;
						case Caching_Mode::READ_CACHE:
							//Put items on cache based on the accessed addresses
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
							} else {
							}
							break;
						case Caching_Mode::WRITE_CACHE:
							//Estimate the request arrival rate
							//Estimate the request service rate
							//Estimate the average size of requests in the cache
							//Fillup the cache space based on accessed adddresses to the estimated average cache size
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
								//Estimate average write service rate
								/*double average_write_arrival_rate, stdev_write_arrival_rate;
								double average_read_arrival_rate, stdev_read_arrival_rate;
								double average_write_service_time, average_read_service_time;*/
								switch (stat->Address_distribution_type)
								{
									case Utils::Address_Distribution_Type::STREAMING:
										break;
									case Utils::Address_Distribution_Type::RANDOM_HOTCOLD:
										break;
									case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
										break;
									case Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM:
										// Exhaustiveness only -- every case here is a no-op stub.
										break;
								}
							} else {
							}
							break;
						case Caching_Mode::WRITE_READ_CACHE:
							//Put items on cache based on the accessed addresses
							if (stat->Type == Utils::Workload_Type::SYNTHETIC) {
							} else {
							}
							break;
					}
				}
				break;
		}
	}

	void DataCacheManagerFlashAdvanced::processNewUserRequest(UserRequest* user_request)
	{
		//This condition shouldn't happen, but we check it
		if (user_request->transactionList.size() == 0) {
			return;
		}

		if (user_request->type == UserRequestType::READ) {
			switch (caching_mode_per_input_stream[user_request->streamId]) {
				case Caching_Mode::TURNED_OFF:
					static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(user_request->transactionList);
					return;
				case Caching_Mode::WRITE_CACHE:
				case Caching_Mode::READ_CACHE:
				case Caching_Mode::WRITE_READ_CACHE:
				{
					auto it = user_request->transactionList.begin();
					while (it != user_request->transactionList.end()) {
						auto* tr = static_cast<NVMTransactionFlashRD*>(*it);

						if (per_stream_cache[tr->Stream_id]->Exists(tr->Stream_id, tr->LPA)) {
							page_status_type available_sectors_bitmap = per_stream_cache[tr->Stream_id]->GetSlot(tr->Stream_id, tr->LPA).State_bitmap_of_existing_sectors & tr->read_sectors_bitmap;

							if (available_sectors_bitmap == tr->read_sectors_bitmap) {
								user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(tr->read_sectors_bitmap);
								delete tr; // <-- prevent leak
								it = user_request->transactionList.erase(it); // returns next iterator
								continue;
							}

							else if (available_sectors_bitmap != 0) {
								user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(available_sectors_bitmap);
								tr->read_sectors_bitmap &= ~available_sectors_bitmap;
								tr->dataAndMetadataSizeInByte -= count_sector_no_from_status_bitmap(available_sectors_bitmap) * SECTOR_SIZE_IN_BYTE;
							}
						}

						++it;
					}

					/*
					std::list<NVMTransaction*>::iterator it = user_request->transactionList.begin();
					while (it != user_request->transactionList.end()) {
						NVMTransactionFlashRD* tr = (NVMTransactionFlashRD*)(*it);
						if (per_stream_cache[tr->Stream_id]->Exists(tr->Stream_id, tr->LPA)) {
							page_status_type available_sectors_bitmap = per_stream_cache[tr->Stream_id]->GetSlot(tr->Stream_id, tr->LPA).State_bitmap_of_existing_sectors & tr->read_sectors_bitmap;
							if (available_sectors_bitmap == tr->read_sectors_bitmap) {
								user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(tr->read_sectors_bitmap);
								user_request->transactionList.erase(it++);//the ++ operation should happen here, otherwise the iterator will be part of the list after erasing it from the list
							} else if (available_sectors_bitmap != 0) {
								user_request->sectorsServicedInCache += count_sector_no_from_status_bitmap(available_sectors_bitmap);
								tr->read_sectors_bitmap = (tr->read_sectors_bitmap & ~available_sectors_bitmap);
								tr->dataAndMetadataSizeInByte -= count_sector_no_from_status_bitmap(available_sectors_bitmap) * SECTOR_SIZE_IN_BYTE;
								it++;
							} else {
								it++;
							}
						} else {
							it++;
						}
					}*/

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
			}
		}
		else//This is a write request
		{
			switch (caching_mode_per_input_stream[user_request->streamId])
			{
				case Caching_Mode::TURNED_OFF:
				case Caching_Mode::READ_CACHE:
					static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(user_request->transactionList);
					return;
			case Caching_Mode::WRITE_CACHE:
			case Caching_Mode::WRITE_READ_CACHE:
			{
				writeToDestageBuffer(user_request);
				return;
			}
			}
		}
	}

	void DataCacheManagerFlashAdvanced::writeToDestageBuffer(UserRequest* user_request)
	{
		//To eliminate race condition, MQSim assumes the management information and user data are stored in separate DRAM modules
		unsigned int cache_eviction_read_size_in_sectors = 0;//The size of data evicted from cache
		unsigned int flash_written_back_write_size_in_sectors = 0;//The size of data that is both written back to flash and written to DRAM
		unsigned int dram_write_size_in_sectors = 0;//The size of data written to DRAM (must be >= flash_written_back_write_size_in_sectors)
		std::list<NVMTransaction*>* evicted_cache_slots = new std::list<NVMTransaction*>;
		std::list<NVMTransaction*> immediate_writeback_transactions;
		auto it = user_request->transactionList.begin();

		int queue_id = user_request->streamId;
		if (shared_dram_request_queue) {
			queue_id = 0;
		}

		while (it != user_request->transactionList.end()) {
			NVMTransactionFlashWR* tr = (NVMTransactionFlashWR*)(*it);
			//If the logical address already exists in the cache
			if (per_stream_cache[tr->Stream_id]->Exists(tr->Stream_id, tr->LPA)) {
				/*MQSim should get rid of writting stale data to the cache.
				* This situation may result from out-of-order transaction execution*/
				DataCacheSlotType slot = per_stream_cache[tr->Stream_id]->GetSlot(tr->Stream_id, tr->LPA);
				sim_time_type timestamp = slot.Timestamp;
				NVM::memory_content_type content = slot.Content;
				if (tr->DataTimeStamp > timestamp) {
					timestamp = tr->DataTimeStamp;
					content = tr->Content;
				}
				per_stream_cache[tr->Stream_id]->UpdateData(tr->Stream_id, tr->LPA, content, timestamp, tr->write_sectors_bitmap | slot.State_bitmap_of_existing_sectors);
			} else {//the logical address is not in the cache
				if (!per_stream_cache[tr->Stream_id]->CheckFreeSlotAvailability()) {
					DataCacheSlotType evicted_slot = per_stream_cache[tr->Stream_id]->EvictOneSlotLru();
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
						//DEBUG2("Evicting page" << evicted_slot.LPA << " from write buffer ")
					}
				}
				per_stream_cache[tr->Stream_id]->InsertWriteData(tr->Stream_id, tr->fdpPlacementIdentifier, tr->LPA, tr->Content, tr->DataTimeStamp, tr->write_sectors_bitmap);
			}
			dram_write_size_in_sectors += count_sector_no_from_status_bitmap(tr->write_sectors_bitmap);

			if (bloom_filter[tr->Stream_id].find(tr->LPA) == bloom_filter[tr->Stream_id].end()) {
				per_stream_cache[tr->Stream_id]->ChangeSlotStatusToWriteback(tr->Stream_id, tr->LPA);
				flash_written_back_write_size_in_sectors += count_sector_no_from_status_bitmap(tr->write_sectors_bitmap);
				bloom_filter[user_request->streamId].insert(tr->LPA);
				tr->userIORequest = nullptr;
				immediate_writeback_transactions.push_back(tr);
			} else {
				delete tr;
			}
			it = user_request->transactionList.erase(it);
		}

		user_request->sectorsServicedInCache += dram_write_size_in_sectors;

		//Issue memory read for cache evictions
		if (evicted_cache_slots->size() > 0) {
			cache_eviction_read_size_in_sectors = 0;
			for (auto* evTr : *evicted_cache_slots) {
				cache_eviction_read_size_in_sectors += count_sector_no_from_status_bitmap(
					((NVMTransactionFlashWR*)evTr)->write_sectors_bitmap);
			}
			back_pressure_buffer_depth[queue_id] += cache_eviction_read_size_in_sectors;
			MemoryTransferInfo* read_transfer_info = new MemoryTransferInfo;
			read_transfer_info->Size_in_bytes = cache_eviction_read_size_in_sectors * SECTOR_SIZE_IN_BYTE;
			read_transfer_info->Related_request = evicted_cache_slots;
			read_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED;
			read_transfer_info->Stream_id = user_request->streamId;
			serviceDramAccessRequest(read_transfer_info);
		}
		else {
			delete evicted_cache_slots;
		}

		//Issue memory write to write data to DRAM
		if (dram_write_size_in_sectors) {
			MemoryTransferInfo* write_transfer_info = new MemoryTransferInfo;
			write_transfer_info->Size_in_bytes = dram_write_size_in_sectors * SECTOR_SIZE_IN_BYTE;
			write_transfer_info->Related_request = user_request;
			write_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED;
			write_transfer_info->Stream_id = user_request->streamId;
			serviceDramAccessRequest(write_transfer_info);
		}

		if (immediate_writeback_transactions.size() > 0) {
			if (back_pressure_buffer_depth[queue_id] + flash_written_back_write_size_in_sectors < back_pressure_buffer_max_depth) {
				back_pressure_buffer_depth[queue_id] += flash_written_back_write_size_in_sectors;
				static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(immediate_writeback_transactions);
			} else {
				for (auto* tr : immediate_writeback_transactions) {
					deferred_writeback_queue_[queue_id].push_back(tr);
				}
			}
		}

		//Reset control data structures used for hot/cold separation 
		if (Simulator->Time() > next_bloom_filter_reset_milestone) {
			bloom_filter[user_request->streamId].clear();
			next_bloom_filter_reset_milestone = Simulator->Time() + bloom_filter_reset_step;
		}

		triggerProactiveWriteback(queue_id);
	}

	void DataCacheManagerFlashAdvanced::handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction)
	{
		DataCacheManagerFlashAdvanced* self = static_cast<DataCacheManagerFlashAdvanced*>(context);
		//First check if the transaction source is a user request or the cache itself
		if (transaction->source != Transaction_Source_Type::USERIO && transaction->source != Transaction_Source_Type::CACHE) {
			return;
		}

		if (transaction->source == Transaction_Source_Type::USERIO) {
			self->broadcastUserMemoryTransactionServicedSignal(transaction);
		}

		/* This is an update read (a read that is generated for a write request that partially updates page data).
		*  An update read transaction is issued in Address Mapping Unit, but is consumed in data cache manager.*/
		if (transaction->type == Transaction_Type::READ) {
			if (((NVMTransactionFlashRD*)transaction)->RelatedWrite != nullptr) {
				((NVMTransactionFlashRD*)transaction)->RelatedWrite->RelatedRead = nullptr;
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
				case Caching_Mode::READ_CACHE:
				case Caching_Mode::WRITE_READ_CACHE:
				{					
					if (((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->Exists(transaction->Stream_id, transaction->LPA)) {
						/*MQSim should get rid of writting stale data to the cache.
						* This situation may result from out-of-order transaction execution*/
						DataCacheSlotType slot = ((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->GetSlot(transaction->Stream_id, transaction->LPA);
						sim_time_type timestamp = slot.Timestamp;
						NVM::memory_content_type content = slot.Content;
						if (((NVMTransactionFlashRD*)transaction)->DataTimeStamp > timestamp) {
							timestamp = ((NVMTransactionFlashRD*)transaction)->DataTimeStamp;
							content = ((NVMTransactionFlashRD*)transaction)->Content;
						}

						((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->UpdateReadData(transaction->Stream_id, transaction->LPA, content,
							timestamp, ((NVMTransactionFlashRD*)transaction)->read_sectors_bitmap | slot.State_bitmap_of_existing_sectors);
					} else  {
						if (!((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->CheckFreeSlotAvailability()) {
							std::list<NVMTransaction*>* evicted_cache_slots = new std::list<NVMTransaction*>;
							DataCacheSlotType evicted_slot = ((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->EvictOneSlotLru();
							if (evicted_slot.Status == Cache_Slot_Status::DIRTY_NO_FLASH_WRITEBACK) {
								MemoryTransferInfo* transfer_info = new MemoryTransferInfo;
								transfer_info->Size_in_bytes = count_sector_no_from_status_bitmap(evicted_slot.State_bitmap_of_existing_sectors) * SECTOR_SIZE_IN_BYTE;
								evicted_cache_slots->push_back(new NVMTransactionFlashWR(
									Transaction_Source_Type::USERIO,
									transaction->Stream_id,
									transfer_info->Size_in_bytes,
									evicted_slot.LPA,
									nullptr,
									IOFlowPriorityClass::UNDEFINED,
									evicted_slot.fdpPlacementIdentifier,
									evicted_slot.Content,
									evicted_slot.State_bitmap_of_existing_sectors,
									evicted_slot.Timestamp));
								transfer_info->Related_request = evicted_cache_slots;
								transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED;
								transfer_info->Stream_id = transaction->Stream_id;
								unsigned int cache_eviction_read_size_in_sectors = count_sector_no_from_status_bitmap(evicted_slot.State_bitmap_of_existing_sectors);
								int sharing_id = transaction->Stream_id;
								if (((DataCacheManagerFlashAdvanced*)self)->shared_dram_request_queue) {
									sharing_id = 0;
								}
								((DataCacheManagerFlashAdvanced*)self)->back_pressure_buffer_depth[sharing_id] += cache_eviction_read_size_in_sectors;
								((DataCacheManagerFlashAdvanced*)self)->serviceDramAccessRequest(transfer_info);
							}
						}
						((DataCacheManagerFlashAdvanced*)self)->per_stream_cache[transaction->Stream_id]->InsertReadData(transaction->Stream_id, transaction->LPA,
							((NVMTransactionFlashRD*)transaction)->Content, ((NVMTransactionFlashRD*)transaction)->DataTimeStamp, ((NVMTransactionFlashRD*)transaction)->read_sectors_bitmap);

						MemoryTransferInfo* transfer_info = new MemoryTransferInfo;
						transfer_info->Size_in_bytes = count_sector_no_from_status_bitmap(((NVMTransactionFlashRD*)transaction)->read_sectors_bitmap) * SECTOR_SIZE_IN_BYTE;
						transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_CACHE_FINISHED;
						transfer_info->Stream_id = transaction->Stream_id;
						((DataCacheManagerFlashAdvanced*)self)->serviceDramAccessRequest(transfer_info);
					}

					transaction->userIORequest->transactionList.remove(transaction);
					if (self->isUserRequestFinished(transaction->userIORequest)) {
						self->broadcastUserRequestServicedSignal(transaction->userIORequest);
					}
					break;
				}
			}
		} else {//This is a write request
			switch (self->caching_mode_per_input_stream[transaction->Stream_id])
			{
				case Caching_Mode::TURNED_OFF:
				case Caching_Mode::READ_CACHE:
					transaction->userIORequest->transactionList.remove(transaction);
					if (self->isUserRequestFinished(transaction->userIORequest)) {
						self->broadcastUserRequestServicedSignal(transaction->userIORequest);
					}
					break;
			case Caching_Mode::WRITE_CACHE:
			case Caching_Mode::WRITE_READ_CACHE:
			{
				int sharing_id = transaction->Stream_id;
				if (self->shared_dram_request_queue) {
					sharing_id = 0;
				}
				unsigned int sectors_freed = transaction->dataAndMetadataSizeInByte / SECTOR_SIZE_IN_BYTE
					+ (transaction->dataAndMetadataSizeInByte % SECTOR_SIZE_IN_BYTE == 0 ? 0 : 1);
				if (self->back_pressure_buffer_depth[sharing_id] >= sectors_freed) {
					self->back_pressure_buffer_depth[sharing_id] -= sectors_freed;
				} else {
					self->back_pressure_buffer_depth[sharing_id] = 0;
				}

				if (self->per_stream_cache[transaction->Stream_id]->Exists(transaction->Stream_id, ((NVMTransactionFlashWR*)transaction)->LPA)) {
					DataCacheSlotType slot = self->per_stream_cache[transaction->Stream_id]->GetSlot(transaction->Stream_id, ((NVMTransactionFlashWR*)transaction)->LPA);
					if (((NVMTransactionFlashWR*)transaction)->DataTimeStamp >= slot.Timestamp) {
						self->per_stream_cache[transaction->Stream_id]->RemoveSlot(transaction->Stream_id, ((NVMTransactionFlashWR*)transaction)->LPA);
					}
				}

				self->dispatchDeferredWritebacks(sharing_id);
				self->triggerProactiveWriteback(sharing_id);
				self->tryBroadcastFreeSlotAvailableInCache(transaction->Stream_id);
				break;
			}
			}
		}
	}

	void DataCacheManagerFlashAdvanced::dispatchDeferredWritebacks(int queue_id)
	{
		while (!deferred_writeback_queue_[queue_id].empty()
			&& back_pressure_buffer_depth[queue_id] < back_pressure_buffer_max_depth) {
			std::list<NVMTransaction*> batch;
			unsigned int batch_sectors = 0;
			while (!deferred_writeback_queue_[queue_id].empty()
				&& back_pressure_buffer_depth[queue_id] + batch_sectors < back_pressure_buffer_max_depth) {
				NVMTransaction* tr = deferred_writeback_queue_[queue_id].front();
				deferred_writeback_queue_[queue_id].pop_front();
				unsigned int tr_sectors = tr->dataAndMetadataSizeInByte / SECTOR_SIZE_IN_BYTE
					+ (tr->dataAndMetadataSizeInByte % SECTOR_SIZE_IN_BYTE == 0 ? 0 : 1);
				batch_sectors += tr_sectors;
				batch.push_back(tr);
			}
			if (batch.size() > 0) {
				back_pressure_buffer_depth[queue_id] += batch_sectors;
				static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(batch);
			}
		}
	}

	void DataCacheManagerFlashAdvanced::triggerProactiveWriteback(int queue_id)
	{
		DataCacheFlash* cache = shared_dram_request_queue ? per_stream_cache[0] : per_stream_cache[queue_id];
		unsigned int capacity = cache->GetCapacity();
		if (capacity == 0) return;

		unsigned int high_threshold = static_cast<unsigned int>(capacity * dirty_writeback_high_watermark_);
		unsigned int low_threshold = static_cast<unsigned int>(capacity * dirty_writeback_low_watermark_);

		if (cache->GetDirtyNoWritebackCount() <= high_threshold) {
			return;
		}

		std::list<NVMTransaction*> writeback_batch;
		unsigned int writeback_sectors = 0;

		while (cache->GetDirtyNoWritebackCount() > low_threshold
			&& back_pressure_buffer_depth[queue_id] + writeback_sectors < back_pressure_buffer_max_depth) {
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
			std::list<NVMTransaction*>* batch_list = new std::list<NVMTransaction*>(writeback_batch);
			read_transfer_info->Related_request = batch_list;
			read_transfer_info->next_event_type = Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED;
			read_transfer_info->Stream_id = writeback_batch.front()->Stream_id;
			serviceDramAccessRequest(read_transfer_info);
		}
	}

	void DataCacheManagerFlashAdvanced::serviceDramAccessRequest(MemoryTransferInfo* request_info)
	{
		if (memory_channel_is_busy) {
			if(shared_dram_request_queue) {
				dram_execution_queue[0].push(request_info);
			} else {
				dram_execution_queue[request_info->Stream_id].push(request_info);
			}
		} else {
			Simulator->RegisterSimEvent(Simulator->Time() + Utils::EstimateDramAccessTime(request_info->Size_in_bytes, dram_row_size,
				dram_busrt_size, dram_burst_transfer_time_ddr, dram_tRCD, dram_tCL, dram_tRP),
				this, request_info, static_cast<int>(request_info->next_event_type));
			memory_channel_is_busy = true;
			dram_execution_list_turn = request_info->Stream_id;
		}
	}

	void DataCacheManagerFlashAdvanced::ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev)
	{
		Data_Cache_Simulation_Event_Type eventType = (Data_Cache_Simulation_Event_Type)ev->Type;
		MemoryTransferInfo* transfer_info = (MemoryTransferInfo*)ev->Parameters;
		std::list<NVMTransaction*>* transactionList = nullptr;

		switch (eventType)
		{
			case Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_USERIO_FINISHED://A user read is service from DRAM cache
			case Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_USERIO_FINISHED:
				((UserRequest*)(transfer_info)->Related_request)->sectorsServicedInCache -= transfer_info->Size_in_bytes / SECTOR_SIZE_IN_BYTE;
				if (isUserRequestFinished((UserRequest*)(transfer_info)->Related_request))
					broadcastUserRequestServicedSignal(((UserRequest*)(transfer_info)->Related_request));
				break;
			case Data_Cache_Simulation_Event_Type::MEMORY_READ_FOR_CACHE_EVICTION_FINISHED://Reading data from DRAM and writing it back to the flash storage
				static_cast<FTL*>(nvm_firmware)->Address_Mapping_Unit->AssignPpaAndDispatch(*((std::list<NVMTransaction*>*)(transfer_info->Related_request)));
				transactionList = (std::list<NVMTransaction*>*)transfer_info->Related_request;
				/*for (std::list<NVMTransaction*>::iterator it = transactionList->begin(); it != transactionList->end(); ++it) {
					delete *it;
				}*/
				delete transactionList;
				break;
			case Data_Cache_Simulation_Event_Type::MEMORY_WRITE_FOR_CACHE_FINISHED://The recently read data from flash is written back to memory to support future user read requests
				break;
		}
		delete transfer_info;

		memory_channel_is_busy = false;
		if (shared_dram_request_queue)	{
			if (dram_execution_queue[0].size() > 0)	{
				MemoryTransferInfo* transfer_info = dram_execution_queue[0].front();
				dram_execution_queue[0].pop();
				Simulator->RegisterSimEvent(Simulator->Time() + Utils::EstimateDramAccessTime(transfer_info->Size_in_bytes, dram_row_size, dram_busrt_size,
					dram_burst_transfer_time_ddr, dram_tRCD, dram_tCL, dram_tRP),
					this, transfer_info, static_cast<int>(transfer_info->next_event_type));
				memory_channel_is_busy = true;
			}
		} else {
			for (unsigned int i = 0; i < stream_count; i++) {
				dram_execution_list_turn++;
				dram_execution_list_turn %= stream_count;
				if (dram_execution_queue[dram_execution_list_turn].size() > 0) {
					MemoryTransferInfo* transfer_info = dram_execution_queue[dram_execution_list_turn].front();
					dram_execution_queue[dram_execution_list_turn].pop();
					Simulator->RegisterSimEvent(Simulator->Time() + Utils::EstimateDramAccessTime(transfer_info->Size_in_bytes, dram_row_size, dram_busrt_size,
						dram_burst_transfer_time_ddr, dram_tRCD, dram_tCL, dram_tRP),
						this, transfer_info, static_cast<int>(transfer_info->next_event_type));
					memory_channel_is_busy = true;
					break;
				}
			}
		}
	}
}
