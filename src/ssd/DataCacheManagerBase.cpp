#include "DataCacheManagerBase.h"
#include "FTL.h"
#include "AddressMappingUnitBase.h"
#include "NVMTransactionFlashRD.h"

namespace SSD_Components
{
	DataCacheManagerBase::DataCacheManagerBase(const sim_object_id_type& id,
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
		unsigned int stream_count)
		: MQSimEngine::SimObject(id),
			host_interface(host_interface),
			nvm_firmware(nvm_firmware),
			dram_row_size(dram_row_size),
			dram_data_rate(dram_data_rate),
			dram_busrt_size(dram_busrt_size),
			dram_tRCD(dram_tRCD),
			dram_tCL(dram_tCL),
			dram_tRP(dram_tRP),
			sharing_mode(sharing_mode),
			caching_mode_per_input_stream(caching_mode_per_input_stream.begin(),
				caching_mode_per_input_stream.begin() + stream_count),
			stream_count(stream_count),
			wasUnderBackpressure(false)
	{
		dram_burst_transfer_time_ddr = (double) ONE_SECOND / (dram_data_rate * 1000 * 1000);
	}

	DataCacheManagerBase::~DataCacheManagerBase() {}

	void DataCacheManagerBase::SetupTriggers()
	{
		SimObject::SetupTriggers();
		host_interface->ConnectToUserRequestArrivedSignal(handleUserRequestArrivedSignal, this);
	}

	void DataCacheManagerBase::StartSimulation() {}
	
	void DataCacheManagerBase::ValidateSimulationConfig() {}

	void DataCacheManagerBase::broadcastUserRequestServicedSignal(UserRequest* user_request)
	{
		auto* ism = host_interface != nullptr ? host_interface->GetInputStreamManager() : nullptr;
		if (ism != nullptr) {
			ism->HandleServicedRequest(user_request);
		}
	}

	void DataCacheManagerBase::BroadcastFreeSlotAvailableInCache(stream_id_type streamId)
	{
		if (host_interface != nullptr) {
			host_interface->NotifyFreeSlotAvailableInCache(streamId);
		}
	}

	void DataCacheManagerBase::broadcastUserMemoryTransactionServicedSignal(NVMTransaction* transaction)
	{
		auto* ism = host_interface != nullptr ? host_interface->GetInputStreamManager() : nullptr;
		if (ism != nullptr) {
			ism->UpdateTransactionStatistics(transaction);
		}
	}

	void DataCacheManagerBase::handleUserRequestArrivedSignal(void* context, UserRequest* user_request)
	{
		DataCacheManagerBase* self = static_cast<DataCacheManagerBase*>(context);
		/* DEALLOCATE IS HANDLED HERE, BEFORE THE VIRTUAL DISPATCH, so that it behaves identically
		 * whichever cache manager is configured.
		 *
		 * This is the one place this implementation deliberately departs from its source
		 * (commit deed0a715ac9), which put the same logic inside
		 * DataCacheManagerFlashSimple::processNewUserRequest only. With Caching_Mechanism
		 * ADVANCED -- a supported, configurable value -- a TRIM would then have fallen through to
		 * the ordinary path, where its per-LPA entries are NVMTransactionFlashRD objects and
		 * would have been serviced as real flash READS: data fetched, nothing deallocated, and no
		 * diagnostic. Silently doing the wrong thing on a supported configuration is worse than
		 * refusing, so the handling lives above both managers instead.
		 *
		 * A deallocate touches no flash: each LPA's mapping entry is cleared and its physical
		 * page marked invalid, and the request retires immediately. GC then reclaims those pages
		 * without copying them. */
		if (user_request->type == UserRequestType::TRIM) {
			FTL* ftl = static_cast<FTL*>(self->nvm_firmware);
			for (NVMTransaction* tr : user_request->transactionList) {
				const stream_id_type sid = tr->Stream_id;
				const LPA_type lpa = static_cast<NVMTransactionFlash*>(tr)->LPA;
				/* TRIM's own per-page sector bitmap -- see
				 * PurgeCachedWriteIfPresent's own comment for why a cached
				 * slot must only lose the sectors actually named here. TRIM
				 * transactions are always constructed as NVMTransactionFlashRD
				 * (the same branch READ uses, in segmentUserRequest), so this
				 * cast is safe. */
				const page_status_type sectors = static_cast<NVMTransactionFlashRD*>(tr)->read_sectors_bitmap;
				/* Purge a still-cached, not-yet-destaged write for
				 * this exact LPA FIRST -- see PurgeCachedWriteIfPresent's own
				 * comment. Ordered before InvalidateLpa, not after: if a
				 * mapping already exists (the write was already destaged),
				 * this is a no-op (nothing left in the cache to purge) and
				 * InvalidateLpa below does the real work exactly as before;
				 * if no mapping exists yet (the defect's own window), this is
				 * the only correction that happens at all, and InvalidateLpa
				 * below still safely no-ops on NO_PPA as it always did. */
				self->PurgeCachedWriteIfPresent(sid, lpa, sectors);
				ftl->Address_Mapping_Unit->InvalidateLpa(sid, lpa);
				delete tr;
			}
			user_request->transactionList.clear();
			self->broadcastUserRequestServicedSignal(user_request);
			return;
		}
		self->processNewUserRequest(user_request);
	}

	void DataCacheManagerBase::SetHostInterface(HostInterfaceBase* host_interface)
	{
		this->host_interface = host_interface;
	}
}
