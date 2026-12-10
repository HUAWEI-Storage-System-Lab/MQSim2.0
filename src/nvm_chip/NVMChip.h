#ifndef NVMChip_H
#define NVMChip_H

#include "../sim/SimObject.h"
#include "NVMMemoryAddress.h"

namespace NVM
{
	class NVMChip : public MQSimEngine::SimObject
	{
	public:
		NVMChip(const sim_object_id_type& id) : SimObject(id) {}
		~NVMChip() override = default;
		virtual void ChangeMemoryStatusPreconditioning(const NVMMemoryAddress* address, const void* status_info) = 0;
	};
}

#endif // !NVMChip_H
