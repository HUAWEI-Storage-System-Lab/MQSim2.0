#ifndef STORAGESUBSYSTEM_H
#define STORAGESUBSYSTEM_H

#include "../communication/PCIeSwitch.h"
#include "../ssd/HostInterfaceBase.h"
#include "../utils/WorkloadStatistics.h"

class StorageSubsystem : public MQSimEngine::SimObject, public MQSimEngine::SimReporter
{
public:
	StorageSubsystem(sim_object_id_type);
	virtual ~StorageSubsystem();

	SSD_Components::HostInterfaceBase* GetHostInterface() const noexcept {
		return _hostInterface;
	}

	virtual void AttachToHost(Communication_Components::PCIeSwitch* pcie_switch, uint16_t pcie_device_id = 0) = 0;
	virtual void PerformPreconditioning(std::vector<Utils::WorkloadStatistics*> workload_stats) = 0;
	void SetHostInterface(SSD_Components::HostInterfaceBase* hostInterface)
	{
		_hostInterface = hostInterface;
	}

protected:
	void ReleaseHostInterface() noexcept;

private:
	SSD_Components::HostInterfaceBase* _hostInterface;
};

#endif //!STORAGESUBSYSTEM_H
