#ifndef SSDDEVICE_H
#define SSDDEVICE_H

#include <vector>
#include <memory>
#include "../sim/SimObject.h"
#include "PreconditioningPlan.h"
#include "../sim/SimReporter.h"
#include "../ssd/SSD_Defs.h"
#include "../ssd/Stats.h"
#include "../ssd/HostInterfaceBase.h"
#include "../ssd/HostInterfaceSATA.h"
#include "../ssd/HostInterfaceNVMe.h"
#include "../ssd/DataCacheManagerBase.h"
#include "../ssd/DataCacheFlash.h"
#include "../ssd/NVMFirmware.h"
#include "../ssd/NVMPHYBase.h"
#include "../ssd/NVMChannelBase.h"
#include "../ssd/ZNSConfig.h"
#include "../ssd/ZoneManager.h"
#include "../communication/PCIeSwitch.h"
#include "../nvm_chip/NVM_Types.h"
#include "../utils/WorkloadStatistics.h"
#include "../storage_subsystem/StorageSubsystem.h"

/************************************************************************************************************
* An SSD device has the following components:                                                               *
*                                                                                                           *
* Host_Interface <---> Data_Cache_Manager <----> NVMFirmware <---> NVM_PHY <---> NVM_Channel <---> Chips   *
*                                                                                                           *
*************************************************************************************************************/

class SSDDevice : public StorageSubsystem
{
public:
	friend class StorageSubsystemBuilder;

	~SSDDevice() override;

	NVM::NVM_Type Memory_Type;
	/* M6.  Exclusively owned: StorageSubsystemBuilder is the only
	 * constructor and SSDDevice's own destructor the only deleter.
	 * FTL::Data_cache_manager is a separate, non-owning raw-pointer alias
	 * to this SAME object (confirmed: never deleted anywhere else) -- the
	 * same split-ownership shape already established for FTL::PHY /
	 * SSDDevice::_PHY, unaffected by this member's own type. */
	std::unique_ptr<SSD_Components::DataCacheManagerBase> Cache_manager;
	/* M6.  Exclusively owned: StorageSubsystemBuilder::buildSSDDevice is the
	 * only constructor, and the only other place a channel pointer value is
	 * ever held is the builder's own local ONFIChannelBase** array, which
	 * NVMPHYONFINVDDR2 takes ownership of as a container only (its
	 * destructor does `delete[] channels`, never `delete` on an element --
	 * see its own comment) -- so this vector is the sole owner of the
	 * channel OBJECTS. Was a raw std::vector<NVMChannelBase*> with a manual
	 * delete loop in the destructor; unique_ptr makes that implicit. */
	std::vector<std::unique_ptr<SSD_Components::NVMChannelBase>> Channels;
	// Owned by the device; non-null iff BlockAllocationSchemeType==ZNS. Reported as a
	// dedicated <SSDDevice.ZNS .../> subsection.
	// M6: exclusively owned, confirmed no other deletion site anywhere.
	std::unique_ptr<SSD_Components::ZNSConfig> ZNS_Config;
	// Runtime zone state + counters. Non-null iff ZNS_Config is non-null;
	// constructed alongside it by the builder.
	// M6: exclusively owned, confirmed no other deletion site anywhere.
	std::unique_ptr<SSD_Components::ZoneManager> Zone_Manager;


	void AttachToHost(Communication_Components::PCIeSwitch* pcie_switch, uint16_t pcie_device_id = 0) override;
	void PerformPreconditioning(std::vector<Utils::WorkloadStatistics*> workload_stats) override;

	/* Plan-driven preconditioning, for a device inside an enclosure.  The
	 * enclosure decided WHICH of this device's logical pages to populate; this
	 * device owns how that state is realized.  Non-timed. */
	SSD_Components::PreconditioningResult PreconditionFromPlan(
		stream_id_type stream_id,
		const SSD_Components::PreconditioningPlan& plan,
		std::map<LPA_type, page_status_type>& pages);
	bool SupportsPreconditioning() const;
	// The indivisible placement unit this device's mapping imposes, in logical
	// pages: 1 for a page-mapped device, a whole zone for ZNS. An enclosure needs
	// it to size its own aggregate selection.
	LPA_type PreconditioningUnitPages() const;

	void StartSimulation() override;
	void ValidateSimulationConfig() override;
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* event) override;

	void SetChannelConfig(unsigned int channelCount, unsigned int chipsPerChannel) noexcept;
	void SetPHY(SSD_Components::NVMPHYBase*);
	SSD_Components::NVMPHYBase* GetPHY();
	void SetFirmware(SSD_Components::NVMFirmware*);
	SSD_Components::NVMFirmware* GetFirmware();

	void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) override;
	unsigned int GetNoOfLHAsInAnNVMWriteUnit();

private:
	// This device's statistics.  Owned here rather than by the FTL because the
	// PHY is constructed before the FTL and writes them too: the device is the
	// one object that exists before every component that touches them and is
	// destroyed after all of them, so a reference handed out at construction is
	// valid for as long as any holder lives and no destruction order matters.
	SSD_Components::DeviceStats Statistics;
	SSDDevice(sim_object_id_type simulationId);
	SSD_Components::NVMFirmware* _firmware;
	SSD_Components::NVMPHYBase* _PHY;

	unsigned int _channelCount;
	unsigned int _chipsPerChannel;
};

#endif //!SSDDEVICE_H
