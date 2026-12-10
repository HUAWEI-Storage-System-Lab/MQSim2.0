#ifndef HOSTFTLBASE_H
#define HOSTFTLBASE_H

#include "../sim/SimObject.h"
#include "../ssd/UserRequest.h"
#include "../sim/SimEvent.h"


namespace SplitFTLComponents
{

	enum class OperationMode { JBOF, SplitFTL };

	class DataCacheBase;
	class HostFTLBase : public MQSimEngine::SimObject
	{
	public:
		HostFTLBase(const sim_object_id_type& id, DataCacheBase* data_cache);
		virtual void ValidateSimulationConfig() = 0;
		virtual void StartSimulation() = 0;
		virtual void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) = 0;

		virtual void HandleUserRequest(SSD_Components::UserRequest* request) = 0;
		static void HandleUserRequestWithContext(void* ctx, SSD_Components::UserRequest* req)
		{
			static_cast<HostFTLBase*>(ctx)->HandleUserRequest(req);
		}
		virtual void OnRequestReadyToBackend(SSD_Components::UserRequest*) {}
		virtual void OnRequestCompleted(SSD_Components::UserRequest*) {}

	protected:
		DataCacheBase* Data_cache;
	};
}

#endif
