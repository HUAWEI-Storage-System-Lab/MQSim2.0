#include "HostFTLBase.h"

namespace SplitFTLComponents
{
	HostFTLBase::HostFTLBase(const sim_object_id_type& id, DataCacheBase* data_cache)
		: MQSimEngine::SimObject(id), Data_cache(data_cache)
	{
	}
}