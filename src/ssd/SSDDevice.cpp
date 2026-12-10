#include <vector>
#include <stdexcept>
#include <ctime>
#include "SSDDevice.h"
#include "../ssd/NVMPHYONFINVDDR2.h"
#include "../ssd/FTL.h"
#include "../ssd/Stats.h"
#include "../ssd/TSUBase.h"
#include "../ssd/FlashBlockManagerBase.h"
#include "../ssd/AddressMappingUnitBase.h"

SSDDevice::SSDDevice(sim_object_id_type simulationId) : StorageSubsystem(simulationId)
{
	Cache_manager = nullptr;
	_firmware = nullptr;
	_PHY = nullptr;
	Memory_Type = NVM::NVM_Type::FLASH;
	_channelCount = 0;
	_chipsPerChannel = 0;
	ZNS_Config = nullptr;
	Zone_Manager = nullptr;
}

SSDDevice::~SSDDevice()
{
	// Tear down borrowers before the components they reference. The base
	// destructor calls this again, so ReleaseHostInterface must be idempotent.
	ReleaseHostInterface();

	// M6: Zone_Manager/Cache_manager are now unique_ptr -- reset() destroys
	// the owned object in the same place the old explicit delete did.
	Zone_Manager.reset();
	Cache_manager.reset();

	if (auto* ftl = dynamic_cast<SSD_Components::FTL*>(_firmware)) {
		delete ftl->GC_and_WL_Unit;
		ftl->GC_and_WL_Unit = nullptr;
		delete ftl->Address_Mapping_Unit;
		ftl->Address_Mapping_Unit = nullptr;
		delete ftl->BlockManager;
		ftl->BlockManager = nullptr;
		delete ftl->TSU;
		ftl->TSU = nullptr;
	}

	delete _firmware;
	_firmware = nullptr;

	// NVMPHY owns only the outer new[] table of channel pointers. Each channel
	// owns its chip array and chips, and SSDDevice owns the channel objects
	// -- Channels.clear() destroys each unique_ptr's own object exactly once,
	// in the same order the old explicit delete loop did.
	delete _PHY;
	_PHY = nullptr;
	Channels.clear();

	// M6: unique_ptr now; reset() in the same place the old explicit delete did.
	ZNS_Config.reset();
}

void SSDDevice::AttachToHost(Communication_Components::PCIeSwitch *pcie_switch, uint16_t pcie_device_id)
{
	this->GetHostInterface()->AttachDeviceToPCIe(pcie_switch, pcie_device_id);
}


void SSDDevice::PerformPreconditioning(std::vector<Utils::WorkloadStatistics*> workload_stats)
{
	time_t start_time = time(0);
	PRINT_MESSAGE("SSD Device preconditioning started .........");
	this->_firmware->PerformPrecondition(workload_stats);
	this->Cache_manager->DoWarmup(workload_stats);
	time_t end_time = time(0);
	uint64_t duration = (uint64_t)difftime(end_time, start_time);
	PRINT_MESSAGE("Finished preconditioning. Duration of preconditioning: " << duration / 3600 << ":" << (duration % 3600) / 60 << ":" << ((duration % 3600) % 60));
}


SSD_Components::PreconditioningResult SSDDevice::PreconditionFromPlan(
	stream_id_type stream_id,
	const SSD_Components::PreconditioningPlan& plan,
	std::map<LPA_type, page_status_type>& pages)
{
	return ((SSD_Components::FTL*)this->_firmware)->PreconditionFromPlan(stream_id, plan, pages);
}

LPA_type SSDDevice::PreconditioningUnitPages() const
{
	return ((SSD_Components::FTL*)this->_firmware)->PreconditioningUnitPages();
}

bool SSDDevice::SupportsPreconditioning() const
{
	return ((SSD_Components::FTL*)this->_firmware)->SupportsPreconditioning();
}

void SSDDevice::StartSimulation()
{
}

void SSDDevice::ValidateSimulationConfig()
{
}

void SSDDevice::ExecuteSimulatorEvent(MQSimEngine::SimEvent *)
{
}

void SSDDevice::ReportResultsInXML(std::string, Utils::XmlWriter &xmlwriter)
{
	std::string tmp;
	tmp = ID();
	xmlwriter.WriteOpenTag(tmp);

	this->GetHostInterface()->ReportResultsInXML(ID(), xmlwriter);
	if (Memory_Type == NVM::NVM_Type::FLASH)
	{
		((SSD_Components::FTL *)this->_firmware)->ReportResultsInXML(ID(), xmlwriter);
		((SSD_Components::FTL *)this->_firmware)->TSU->ReportResultsInXML(ID(), xmlwriter);

		for (unsigned int channel_cntr = 0; channel_cntr < _channelCount; channel_cntr++)
		{
			for (unsigned int chip_cntr = 0; chip_cntr < _chipsPerChannel; chip_cntr++)
			{
				((SSD_Components::ONFIChannelBase *)Channels[channel_cntr].get())->Chips[chip_cntr]->ReportResultsInXML(ID(), xmlwriter);
			}
		}
	}
	// In ZNS mode the Zone_Manager owns the <SSDDevice.ZNS> subsection because
	// it has the runtime stats. ZNS_Config provides the geometry, which the
	// manager reads through the const pointer it was constructed with.
	if (Zone_Manager != nullptr)
	{
		unsigned int waf_times_1000 = 1000;
		bool waf_valid = false;
		unsigned int erase_spread = 0;
		if (Memory_Type == NVM::NVM_Type::FLASH && this->_firmware != nullptr)
		{
			auto* ftl = static_cast<SSD_Components::FTL*>(this->_firmware);
			// This device's own program counts: the write amplification reported
			// under this device must be computed from the writes this device did.
			const uint64_t user_prog = Statistics.IssuedUserIOProgramTransaction;
			if (user_prog > 0)
			{
				const uint64_t gc_prog = Statistics.IssuedGCProgramTransaction;
				const uint64_t map_prog = Statistics.IssuedMappingProgramTransaction;
				waf_times_1000 = static_cast<unsigned int>((user_prog + gc_prog + map_prog) * 1000ull / user_prog);
				waf_valid = true;
			}
			// waf_valid stays false when user_prog==0: waf_times_1000 above is a
			// placeholder (1000) in that case, not a measurement -- see
			// ZoneManager::ReportResultsInXML's own comment for why this is
			// reported as a separate, explicit attribute instead of overloading
			// the existing field's value or changing its type.
			if (ftl->BlockManager != nullptr)
			{
				erase_spread = ftl->BlockManager->GetGlobalEraseCountSpread();
			}
		}
		Zone_Manager->ReportResultsInXML(ID(), xmlwriter, waf_times_1000, waf_valid, erase_spread);
	}
	xmlwriter.WriteCloseTag();
}

unsigned int SSDDevice::GetNoOfLHAsInAnNVMWriteUnit()
{
	return GetHostInterface()->GetNoOfLHAsInAnNVMWriteUnit();
}

void SSDDevice::SetChannelConfig(unsigned int channelCount, unsigned int chipsPerChannel) noexcept
{
	_channelCount = channelCount;
	_chipsPerChannel = chipsPerChannel;
}

void SSDDevice::SetPHY(SSD_Components::NVMPHYBase* PHY)
{
	this->_PHY = PHY;
}

SSD_Components::NVMPHYBase* SSDDevice::GetPHY()
{
	return this->_PHY;
}

void SSDDevice::SetFirmware(SSD_Components::NVMFirmware* firmware)
{
	this->_firmware = firmware;
}

SSD_Components::NVMFirmware* SSDDevice::GetFirmware()
{
	return this->_firmware;
}
