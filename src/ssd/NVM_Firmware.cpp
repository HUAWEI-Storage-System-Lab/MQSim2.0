#include "NVMFirmware.h"

namespace SSD_Components
{
	NVMFirmware::NVMFirmware(const sim_object_id_type& id, DataCacheManagerBase* data_cache_manager)
		: MQSimEngine::SimObject(id), Data_cache_manager(data_cache_manager)
	{
	}

	void NVMFirmware::ValidateSimulationConfig()
	{
	}
}