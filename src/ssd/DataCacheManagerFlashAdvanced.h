#ifndef DATACACHEMANAGERFLASHADVANCED_H
#define DATACACHEMANAGERFLASHADVANCED_H

#include <list>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "SSD_Defs.h"
#include "DataCacheManagerBase.h"
#include "DataCacheFlash.h"
#include "NVMTransactionFlash.h"

namespace SSD_Components
{
	/*
	Assumed hardware structure:
			waiting_user_requests_queue_for_dram_free_slot (a user write request is enqueued into this queue if DRAM is full. For a user read request, there is no need for DRAM free slot and thus no queue.)
					 |
					 |
					\|/
			dram_execution_queue (the transfer request goes here if DRAM can service it but the memory channel is busy)
					 |
					 |
					\|/
			 --------------------------------------------------|------------------------
			|     DRAM DataCacheFlash Main Data Space                   |   Back Pressure Space  | ---------->To the flash backend
			 --------------------------------------------------|------------------------
	*/
	class DataCacheManagerFlashAdvanced : public DataCacheManagerBase
	{
	public:
		DataCacheManagerFlashAdvanced(
			const sim_object_id_type& id,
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
			double dirty_writeback_low_watermark);
		~DataCacheManagerFlashAdvanced();
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev) override;
		void SetupTriggers() override;
		void DoWarmup(std::vector<Utils::WorkloadStatistics*> workload_stats) override;
		bool CanAcceptMoreUserIO() override;
		/* See DataCacheManagerBase::PurgeCachedWriteIfPresent's own
		 * comment. */
		void PurgeCachedWriteIfPresent(stream_id_type stream_id, LPA_type lpa, page_status_type sectors_being_deallocated) override;
	private:
		NVMPHYONFI * flash_controller;
		unsigned int capacity_in_bytes, capacity_in_pages;
		unsigned int sector_no_per_page;
		DataCacheFlash** per_stream_cache;
		bool memory_channel_is_busy;
		
		void processNewUserRequest(UserRequest* user_request) override;
		void writeToDestageBuffer(UserRequest* user_request);//Used in the WRITE_CACHE and WRITE_READ_CACHE modes in which the DRAM space is used as a destage buffer
		std::queue<MemoryTransferInfo*>* dram_execution_queue;//The list of user requests that are waiting for free space in DRAM
		bool shared_dram_request_queue;
		int dram_execution_list_turn;
		unsigned int back_pressure_buffer_max_depth;
		unsigned int *back_pressure_buffer_depth;
		std::unordered_set<LPA_type>* bloom_filter;
		sim_time_type bloom_filter_reset_step = 60000000000;
		sim_time_type next_bloom_filter_reset_milestone = 0;

		double dirty_writeback_high_watermark_;
		double dirty_writeback_low_watermark_;
		std::list<NVMTransaction*>* deferred_writeback_queue_;

		void triggerProactiveWriteback(int queue_id);
		void dispatchDeferredWritebacks(int queue_id);
		void tryBroadcastFreeSlotAvailableInCache(stream_id_type streamId);

		static void handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction);
		void serviceDramAccessRequest(MemoryTransferInfo* request_info);
	};
}

#endif // !DATACACHEMANAGERFLASHADVANCED_H
