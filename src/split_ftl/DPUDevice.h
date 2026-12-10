#ifndef DPUDEVICE_H
#define DPUDEVICE_H

#include "../storage_subsystem/StorageSubsystem.h"
#include "../split_ftl/HostFTLBase.h"
#include "../communication/PCIeSwitch.h"
#include "../communication/PCIeLink.h"
#include "../communication/PCIeMessage.h"
#include "../communication/PCIeRootComplex.h"
#include "../communication/RDMANIC.h"
#include "../communication/RDMANetwork.h"
#include "DPUHostInterface.h"
#include "../ssd/SSDDevice.h"
#include <vector>

namespace SplitFTLComponents
{
	// Forward declarations only: DPUDevice stores but never calls into these
	// through anything but a pointer, so the full definitions are not needed
	// here. DataCacheBase is already visible transitively through
	// HostFTLBase.h's own forward declaration.
	class DeviceManager;

	struct StorageDeviceCharacteristic
	{
		unsigned int ChannelNo;
		unsigned int ChipsPerChannel;
		unsigned int DieNoPerChip;
		unsigned int PlaneNoPerDie;
		unsigned int BlockNoPerPlane;
		unsigned int PageNoPerBlock;
		unsigned int PageSizeInSectors;
		unsigned int MaxAlloweBlockEraseCount;
	};

	class DPUDevice : public StorageSubsystem
	{
	public:
		friend class StorageSubsystemBuilder;

		DPUDevice(sim_object_id_type simulationId, Communication_Components::RDMANIC* nic);
		~DPUDevice() override;

		void AttachToNic(SplitFTLComponents::DPUHostInterface* host_interface);
		void SetBackendSSDs(SSDDevice** ssds, unsigned int count);
		void AttachToHost(Communication_Components::PCIeSwitch* pcieSwitch, uint16_t pcie_device_id = 0) override;
		void PerformPreconditioning(std::vector<Utils::WorkloadStatistics*> workloadStats) override;

		void StartSimulation() override;
		void ValidateSimulationConfig() override;
		void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

		void SetFirmware(SplitFTLComponents::HostFTLBase*);

		/* Ownership transfer from StorageSubsystemBuilder.  Every
		 * pointer handed to one of these setters becomes exclusively owned by
		 * this DPUDevice and is released in ~DPUDevice(): before this repair
		 * nothing in the simulator ever freed any of them. None of these objects is reachable from
		 * more than one DPUDevice in the current architecture -- a storage
		 * subsystem configuration builds exactly one DPU over its own backend
		 * array (StorageSubsystemParameterSet has a single Storage_Subsystem_
		 * Configuration field; there is no multi-DPU/shared-backend topology in
		 * the supported config schema) -- so exclusive ownership here is not an
		 * assumption, it is the only topology the builder can produce. */
		void SetDataCache(SplitFTLComponents::DataCacheBase* data_cache);
		void SetDeviceManager(SplitFTLComponents::DeviceManager* device_manager);
		void SetFabric(Communication_Components::RDMANetwork* rdma_network,
			Communication_Components::RDMANIC* host_nic,
			std::vector<Communication_Components::PCIeLink*> backend_pcie_links,
			std::vector<Communication_Components::PCIeSwitch*> backend_pcie_switches);

		void ReportResults(std::string name_prefix, Utils::XmlWriter& xmlwriter);
		void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;
		unsigned int GetNoOfLHAsInAnNVMWriteUnit();

	private:
		SplitFTLComponents::HostFTLBase* _firmware;
		Communication_Components::RDMANIC* nic_;
		SSDDevice** backend_ssds_ = nullptr;
		unsigned int backend_ssd_count_ = 0;

		// Owned since the ownership-transfer fix; see SetDataCache/SetDeviceManager/SetFabric
		// above. nullptr (or empty) until the builder transfers ownership, and
		// again after ~DPUDevice() releases them, so repeated or partial
		// construction can never double-delete.
		SplitFTLComponents::DataCacheBase* data_cache_ = nullptr;
		SplitFTLComponents::DeviceManager* device_manager_ = nullptr;
		Communication_Components::RDMANetwork* rdma_network_ = nullptr;
		Communication_Components::RDMANIC* host_nic_ = nullptr;
		std::vector<Communication_Components::PCIeLink*> backend_pcie_links_;
		std::vector<Communication_Components::PCIeSwitch*> backend_pcie_switches_;
	};
}

#endif //!DPUDEVICE_H
