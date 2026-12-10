#ifndef NVMPHYBASE_H
#define NVMPHYBASE_H

#include "../sim/SimObject.h"
#include "../nvm_chip/NVMChip.h"

namespace SSD_Components
{
	class NVMPHYBase : public MQSimEngine::SimObject
	{
	public:
		NVMPHYBase(const sim_object_id_type& id);
		~NVMPHYBase() override;
		virtual void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, const void* status_info) = 0;
		virtual void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress* address, void* status_info) = 0;
	};
}

#endif // !NVMPHYBASE_H
