#ifndef DATACACHEBASE_H
#define DATACACHEBASE_H

#include "../sim/SimObject.h"
#include "../ssd/UserRequest.h"
#include "../ssd/HostInterfaceBase.h"

namespace SplitFTLComponents
{
	class DataCacheBase : public MQSimEngine::SimObject
	{
	public:
		DataCacheBase(const sim_object_id_type& id) : MQSimEngine::SimObject(id) {}
		virtual ~DataCacheBase() {}

		virtual void HandleUserRequest(SSD_Components::UserRequest* request) = 0;
		virtual bool CanAcceptMoreUserIO() const { return true; }

		void SetUserRequestServicedTarget(SSD_Components::HostInterfaceBase* target) { user_request_serviced_target_ = target; }

	protected:
		SSD_Components::HostInterfaceBase* user_request_serviced_target_ = nullptr;

		void broadcastUserRequestServicedSignal(SSD_Components::UserRequest* request)
		{
			if (user_request_serviced_target_ != nullptr) {
				user_request_serviced_target_->NotifyUserRequestServiced(request);
			}
		}
	};
}

#endif // !DATACACHEBASE_H