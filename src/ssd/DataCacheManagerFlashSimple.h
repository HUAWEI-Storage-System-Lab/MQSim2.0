#ifndef DATACACHEMANAGERFLASHSIMPLE_H
#define DATACACHEMANAGERFLASHSIMPLE_H

#include <cstdint>
#include <list>
#include <queue>
#include <unordered_map>
#include "../nvm_chip/FlashMemory/FlashTypes.h"
#include "SSD_Defs.h"
#include "DataCacheManagerBase.h"
#include "DataCacheFlash.h"
#include "NVMTransactionFlash.h"

namespace SSD_Components
{
	class NVMTransactionFlashWR;

	/*
	 * Simple write buffer with power-loss protection: all data in the buffer is
	 * guaranteed to be written to flash. Writes are acknowledged as soon as they
	 * are written to DRAM. A single shared DRAM channel models memory bandwidth.
	 */
	class DataCacheManagerFlashSimple : public DataCacheManagerBase
	{
	public:
		DataCacheManagerFlashSimple(const sim_object_id_type& id, HostInterfaceBase* host_interface, NVMFirmware* firmware, NVMPHYONFI* flash_controller,
			unsigned int total_capacity_in_bytes,
			unsigned int dram_row_size, unsigned int dram_data_rate, unsigned int dram_busrt_size, sim_time_type dram_tRCD, sim_time_type dram_tCL, sim_time_type dram_tRP,
			const std::vector<Caching_Mode>& caching_mode_per_input_stream, Cache_Sharing_Mode sharing_mode, unsigned int stream_count, unsigned int sector_no_per_page, unsigned int back_pressure_buffer_max_depth,
			double dirty_writeback_high_watermark, double dirty_writeback_low_watermark,
			unsigned int write_staging_sram_capacity_bytes, unsigned int write_staging_sram_bandwidth_MBps,
			unsigned int write_staging_dram_capacity_bytes);
		~DataCacheManagerFlashSimple();
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev) override;
		void SetupTriggers() override;
		void DoWarmup(std::vector<Utils::WorkloadStatistics*> workload_stats) override;
		bool CanAcceptMoreUserIO() override;
		/* See DataCacheManagerBase::PurgeCachedWriteIfPresent's own
		 * comment. */
		void PurgeCachedWriteIfPresent(stream_id_type stream_id, LPA_type lpa, page_status_type sectors_being_deallocated) override;
	private:
		void tryBroadcastFreeSlotAvailableInCache(stream_id_type streamId);
		NVMPHYONFI* flash_controller;
		unsigned int capacity_in_bytes;
		unsigned int sector_no_per_page;
		DataCacheFlash** per_stream_cache;
		bool shared_cache;
		unsigned int queue_count;

		void processNewUserRequest(UserRequest* user_request) override;
		void writeToDestageBuffer(UserRequest* user_request);

		std::queue<MemoryTransferInfo*> dram_execution_queue;
		bool memory_channel_is_busy = false;
		unsigned int back_pressure_buffer_max_depth;
		unsigned int* back_pressure_buffer_depth;

		double dirty_writeback_high_watermark_;
		double dirty_writeback_low_watermark_;

		void triggerProactiveWriteback(unsigned int queue_id);

		static void handleTransactionServicedSignalFromPHY(void* context, NVMTransactionFlash* transaction);
		void serviceDramAccessRequest(MemoryTransferInfo* request_info);

		/* Finite write-staging capacity for Device_Level_Data_Caching_Mode=
		 * TURNED_OFF streams. Logically distinct from the per-stream
		 * DataCacheFlash cache above (which WRITE_CACHE streams use and this
		 * mechanism never touches): a device-wide pair of byte-occupancy
		 * counters, SRAM-first, with DRAM as optional overflow -- see
		 * processNewUserRequest's TURNED_OFF write branch and
		 * handleTransactionServicedSignalFromPHY's TURNED_OFF write-completion
		 * branch for reservation and release. */
		unsigned int write_staging_sram_capacity_bytes;
		unsigned int write_staging_sram_bandwidth_MBps;
		unsigned int write_staging_dram_capacity_bytes;
		bool any_turned_off_stream;
		uint64_t staging_sram_occupied_bytes = 0;
		uint64_t staging_dram_occupied_bytes = 0;
		/* Per-transaction tag: true = this transaction's bytes were charged to
		 * DRAM staging, false = SRAM. Populated at reservation time (request
		 * admission), consumed and erased at release time (physical NAND
		 * completion) -- exact, not aggregate, so a request whose transactions
		 * straddle both pools releases each transaction from the pool it was
		 * actually charged to. */
		std::unordered_map<NVMTransactionFlashWR*, bool> staging_pool_of_transaction;
		/* CanAcceptMoreUserIO only ever gates FETCHING the next
		 * request to require room for one page; with a host interface that
		 * fetches several requests in one batch off a single such check
		 * (Queue_Fetch_Size), a later request in that same batch can reach
		 * processNewUserRequest when the buffer has since filled from an
		 * earlier one in the SAME batch -- confirmed reachable directly,
		 * with this example's own unmodified Example 02 write-only
		 * workload. A request can also be larger, on its own, than the
		 * entire configured staging capacity (confirmed reachable directly
		 * with Example 06's own ZNS zone-fill workload, one HostIORequest
		 * spanning far more pages than one staging buffer's worth) --
		 * processNewUserRequest admits as many of a request's own leading
		 * transactions as currently fit and leaves the rest in its
		 * transactionList, so a request parked here may already be
		 * partially admitted, not necessarily untouched. Neither case is a
		 * configuration defect (the remainder fits once something drains);
		 * parked here, in arrival order, and retried from
		 * handleTransactionServicedSignalFromPHY's own TURNED_OFF-write
		 * release branch, the one existing point that already knows
		 * capacity just changed. Only ever the FRONT request is retried on
		 * a given release; a request that still has a remainder after that
		 * retry is left at the front rather than skipped past, so a later,
		 * smaller arrival can never cut ahead of an earlier one still
		 * waiting. */
		std::queue<UserRequest*> deferred_write_requests_;
		void retryDeferredWriteRequests();

		bool sram_channel_is_busy = false;
		std::queue<MemoryTransferInfo*> sram_execution_queue;
		void serviceSramAccessRequest(MemoryTransferInfo* request_info);
		sim_time_type estimateSramTransferTime(unsigned int bytes) const;
		bool writeStagingHasRoomForOnePage() const;
		/* Shared by the admission dry run and the real reservation
		 * pass in processNewUserRequest's TURNED_OFF write branch, so the two
		 * can never independently drift on what "fits" means. Given the
		 * occupancy a sequential walk has reached so far (sram_used/
		 * dram_used -- NOT necessarily the live staging_*_occupied_bytes
		 * counters, since the dry run advances its own local copies),
		 * returns whether `bytes` fits in SRAM or DRAM without exceeding
		 * either configured capacity, and if so, which one (`use_dram`). */
		bool stagingFits(unsigned int bytes, unsigned int sram_used, unsigned int dram_used, bool& use_dram) const;
	};
}

#endif // !DATACACHEMANAGERFLASHSIMPLE_H
