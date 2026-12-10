#ifndef DATACACHE_H
#define DATACACHE_H

#include "DataCacheBase.h"
#include "HostFTLBase.h"

namespace SplitFTLComponents
{
	enum class CacheMode { WRITE_BACK_CACHE, WRITE_THROUGH_CACHE };

	class DataCache : public DataCacheBase
	{
	public:
		DataCache(const sim_object_id_type& id, CacheMode mode, 
			unsigned int capacity, unsigned int dram_row_size, unsigned int dram_data_rate, 
			unsigned int dram_burst_size, unsigned int dram_trcd, unsigned int dram_tcl, unsigned int dram_trp);
		~DataCache();

		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

		void HandleUserRequest(SSD_Components::UserRequest* request) override;
		void CompleteBackendRequest(SSD_Components::UserRequest* request);
		bool CanAcceptMoreUserIO() const override;

		typedef void(*UserRequestReadyToBackendSignalHandlerType)(void* context, SSD_Components::UserRequest*);
		void ConnectToUserRequestReadyToBackendSignal(UserRequestReadyToBackendSignalHandlerType function, void* context)
		{
			connected_user_request_ready_handlers.push_back(std::make_pair(context, function));
		}
		void SetReadyToBackendTarget(HostFTLBase* target) { ready_to_backend_target_ = target; }

	private:
		HostFTLBase* ready_to_backend_target_ = nullptr;
		CacheMode mode;
		unsigned int capacity;
		unsigned int in_flight_bytes_;
		unsigned int dram_row_size;
		unsigned int dram_data_rate;
		unsigned int dram_burst_size;
		unsigned int dram_trcd;
		unsigned int dram_tcl;
		unsigned int dram_trp;

		sim_time_type calculateDRAMDelay(unsigned int bytes);
		
		std::vector<std::pair<void*, UserRequestReadyToBackendSignalHandlerType> > connected_user_request_ready_handlers;

		void broadcastUserRequestReadyToBackendSignal(SSD_Components::UserRequest* request)
		{
			if (ready_to_backend_target_ != nullptr) {
				ready_to_backend_target_->OnRequestReadyToBackend(request);
			}
			for (auto& binding : connected_user_request_ready_handlers) {
				binding.second(binding.first, request);
			}
		}

		enum class DataCache_Event_Type {
			DRAM_ACCESS_FINISHED,
			DRAM_READ_FOR_HOST_FINISHED
		};
	};
}

#endif // !DATACACHE_H