#ifndef DATACACHEMANAGERBASE_H
#define DATACACHEMANAGERBASE_H

#include <vector>
#include "../sim/SimObject.h"
#include "CachingMode.h"
#include "HostInterfaceBase.h"
#include "UserRequest.h"
#include "NVMFirmware.h"
#include "NVMPHYONFI.h"
#include "../utils/WorkloadStatistics.h"
#include "../utils/DRAMDelayEstimation.h"

namespace SSD_Components
{
	class NVMFirmware;
	class HostInterfaceBase;
	enum class Caching_Mechanism { SIMPLE, ADVANCED };
	//How the cache space is shared among the concurrently running I/O flows/streams
	enum class Cache_Sharing_Mode { SHARED,//each application has access to the entire cache space
		EQUAL_PARTITIONING}; 
	class DataCacheManagerBase: public MQSimEngine::SimObject
	{
		friend class DataCacheManagerFlashAdvanced;
		friend class DataCacheManagerFlashSimple;
	public:
		DataCacheManagerBase(const sim_object_id_type& id,
			HostInterfaceBase* host_interface,
			NVMFirmware* nvm_firmware,
			unsigned int dram_row_size,
			unsigned int dram_data_rate,
			unsigned int dram_busrt_size,
			sim_time_type dram_tRCD,
			sim_time_type dram_tCL,
			sim_time_type dram_tRP,
			const std::vector<Caching_Mode>& caching_mode_per_input_stream,
			Cache_Sharing_Mode sharing_mode,
			unsigned int stream_count);
		virtual ~DataCacheManagerBase();
		void SetupTriggers();
		void StartSimulation();
		void ValidateSimulationConfig();

		void SetHostInterface(HostInterfaceBase* host_interface);
		virtual void DoWarmup(std::vector<Utils::WorkloadStatistics*> workload_stats) = 0;
		virtual bool CanAcceptMoreUserIO() { return true; }
		/* Stage B2 physical-quiescence barrier support-envelope validation.
		 * Read-only; this is the one already-existing field (above) that
		 * answers "what caching mode was this stream actually configured
		 * with" -- no new state, no change to caching behaviour. See
		 * IOFlowMultiProducerSynthetic::SetFtlForPhaseBarrier, the sole
		 * caller. */
		inline Caching_Mode GetCachingMode(stream_id_type stream_id) const
		{
			return caching_mode_per_input_stream[stream_id];
		}
	protected:
		HostInterfaceBase* host_interface;
		NVMFirmware* nvm_firmware;
		unsigned int dram_row_size;//The size of the DRAM rows in bytes
		unsigned int dram_data_rate;//in MT/s
		unsigned int dram_busrt_size;
		double dram_burst_transfer_time_ddr;//The transfer time of two bursts, changed from sim_time_type to double to increase precision
		sim_time_type dram_tRCD, dram_tCL, dram_tRP;//DRAM access parameters in nano-seconds
		Cache_Sharing_Mode sharing_mode;
		// The caching mode of each input stream this manager services, indexed by
		// stream id.  One manager, one device: the mode for a stream is the mode
		// the manager servicing that stream was configured with.
		//
		// It used to be `static Caching_Mode*`, and every constructor did
		// `this->caching_mode_per_input_stream = new Caching_Mode[stream_count]`
		// on that static - so each new cache manager replaced the modes every
		// other manager was already reading, and leaked the array it replaced.
		// StorageSubsystemBuilder::buildSSDDevice builds one cache manager per
		// device, so with more than one device the last one constructed decided
		// the caching mode for all of them.  The container also carries its own
		// length, which the array did not: the reads index it by stream id.
		std::vector<Caching_Mode> caching_mode_per_input_stream;
		unsigned int stream_count;
		bool wasUnderBackpressure = false;

		void broadcastUserRequestServicedSignal(UserRequest* user_request);
		void broadcastUserMemoryTransactionServicedSignal(NVMTransaction* transaction);
		void BroadcastFreeSlotAvailableInCache(stream_id_type streamId);

		static void handleUserRequestArrivedSignal(void* context, UserRequest* user_request);
		virtual void processNewUserRequest(UserRequest* user_request) = 0;
		/* A TRIM is dispatched straight to
		 * AddressMappingUnitBase::InvalidateLpa (handleUserRequestArrivedSignal's
		 * own TRIM branch, below) without ever consulting this cache manager's
		 * own per-stream cache. For a write still sitting there -- acknowledged
		 * to the host, not yet destaged/written back -- InvalidateLpa's own
		 * mapping lookup finds NO_PPA (no mapping is ever created until
		 * AssignPpaAndDispatch actually runs, at eviction or proactive
		 * writeback time) and its own "never mapped" case applies: a silent
		 * no-op. The deallocate is acknowledged as successful, but the cached
		 * write is untouched and is later destaged to flash exactly as if the
		 * TRIM had never been issued (confirmed directly -- a
		 * 4-page WRITE_CACHE device, 20 writes, one TRIM of LPA 0 immediately
		 * after its own write: Issued_UserIO_Flash_Program_Transaction is 20
		 * either way).
		 *
		 * This hook is the hand-in handleUserRequestArrivedSignal needs to also
		 * purge (not merely invalidate the as-yet-nonexistent mapping for) a
		 * matching, not-yet-destaged cache entry before it can be stale-
		 * resurrected. Default no-op: a cache manager with no notion of a
		 * not-yet-dispatched per-LPA entry (there is currently only one
		 * concrete shape, DataCacheFlash, shared by both FlashSimple and
		 * FlashAdvanced) has nothing to purge.
		 *
		 * sectors_being_deallocated: the TRIM's own per-page sector bitmap
		 * (re-verification of this hook found the original,
		 * bitmap-oblivious version discarded a cached slot's OTHER,
		 * un-named sectors whenever a TRIM named only part of that same
		 * page -- confirmed with two partial-page writes to one LPA
		 * followed by a TRIM of only one of them).
		 * Only the sectors actually named are ever cleared; the slot
		 * itself is removed only once nothing it still holds remains
		 * un-named. */
		virtual void PurgeCachedWriteIfPresent(stream_id_type /*stream_id*/, LPA_type /*lpa*/, page_status_type /*sectors_being_deallocated*/) {}

		bool isUserRequestFinished(const UserRequest* user_request) { return (user_request->transactionList.size() == 0 && user_request->sectorsServicedInCache == 0); }
	};
}

#endif // !DATACACHEMANAGERBASE_H
