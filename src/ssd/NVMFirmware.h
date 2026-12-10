#ifndef NVM_FIRMWARE_H
#define NVM_FIRMWARE_H

#include <vector>
#include "../sim/SimObject.h"
#include "../utils/WorkloadStatistics.h"
#include "NVMTransaction.h"
#include "DataCacheManagerBase.h"

namespace SSD_Components
{
	class DataCacheManagerBase;
	class NVMFirmware : public MQSimEngine::SimObject
	{
	public:
		NVMFirmware(const sim_object_id_type& id, DataCacheManagerBase* data_cache_manager);
		virtual ~NVMFirmware() = default;
		void ValidateSimulationConfig();
		DataCacheManagerBase* Data_cache_manager;
		virtual LPA_type LBAToLPA(LHA_type lha) = 0;
		virtual page_status_type PageAccessBitmap(LHA_type lha) = 0;//Returns a bitstring with only one bit in it and determines which subunit (e.g., sub-page in flash memory) is accessed with the target NVM unit (e.g., page in flash memory). If the NVM access unit is B_nvm bytes in size and the LHA_type unit is B_lha bytes in size, then the returned bistream has b bits where b = ceiling(B_nvm / B_lha). 
		virtual void PerformPrecondition(std::vector<Utils::WorkloadStatistics*> workload_stats) = 0;
		virtual void ReportResultsInXML(std::string name_prefix, Utils::XmlWriter& xmlwriter) = 0;
	};
}

#endif // !NVM_FIRMWARE_H
