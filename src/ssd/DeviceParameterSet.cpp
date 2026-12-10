#include "DeviceParameterSet.h"
#include "PslcCapacityModel.h"
#include <set>
#include <string>
#include "../utils/XmlDuplicateCheck.h"
#include "../communication/DelayParameter.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <sstream>
#include <vector>

namespace {
/* Shared by every queue/coalescing parameter stored as uint16_t
 * (IO_Queue_Depth, Queue_Fetch_Size, Write_Completion_Coalescing_Threshold,
 * Write_Completion_Coalescing_Min_InFlight). std::stoull parses into a 64-bit
 * value and the prior code cast it straight down to uint16_t, so a value like
 * 70000 silently became 4464 (70000 mod 65536) with no error at all.
 * Mirrors Communication_Components::ParseBoundedDelayNs's own digits-only,
 * reject-rather-than-repair style.
 *
 * allowZero defaults to false: IO_Queue_Depth and Queue_Fetch_Size are both
 * documented as "positive integer values" and a zero of either does not
 * describe a usable device. Write_Completion_Coalescing_Threshold is the one
 * caller that passes true -- its own field comment documents 0 as "disables",
 * a real, meaningful configuration, not an error. */
uint16_t ParseBoundedUInt16(const std::string& raw, const char* parameterName, bool allowZero = false) {
	const auto first = raw.find_first_not_of(" \t\r\n");
	const auto last = raw.find_last_not_of(" \t\r\n");
	const std::string value = (first == std::string::npos) ? std::string()
		: raw.substr(first, last - first + 1);
	if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
		PRINT_ERROR(parameterName << " is \"" << value << "\", which is not a whole "
			<< "number; it cannot be negative, signed, fractional, or suffixed.")
	}
	unsigned long long parsed = 0;
	try {
		parsed = std::stoull(value);
	} catch (const std::out_of_range&) {
		PRINT_ERROR(parameterName << " is \"" << value << "\", which is far larger than this "
			<< "parameter's own range; it must fit in 16 bits (0-" <<
			std::numeric_limits<uint16_t>::max() << ").")
	}
	if ((!allowZero && parsed == 0) || parsed > std::numeric_limits<uint16_t>::max()) {
		PRINT_ERROR(parameterName << " must be " << (allowZero ? "a" : "a positive") <<
			" integer representable in 16 bits (" << (allowZero ? "0" : "1") << "-" <<
			std::numeric_limits<uint16_t>::max() << "); got " << parsed)
	}
	return static_cast<uint16_t>(parsed);
}
}  // namespace

int DeviceParameterSet::Seed = 123;//Seed for random number generation (used in device's random number generators)
bool DeviceParameterSet::Enabled_Preconditioning = true;
NVM::NVM_Type DeviceParameterSet::Memory_Type = NVM::NVM_Type::FLASH;
HostInterface_Types DeviceParameterSet::HostInterface_Type = HostInterface_Types::NVME;
SSD_Components::BlockAllocationSchemeType DeviceParameterSet::Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::MultiStream;
bool DeviceParameterSet::NVMeFDPEnabled = false;
SSD_Components::RUHIsolationModes DeviceParameterSet::NVMeFDPMode = SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED;
bool DeviceParameterSet::pSLC_Enabled = false;
unsigned int DeviceParameterSet::pSLC_Reservation_Percent = 0;
bool DeviceParameterSet::pSLC_Reservation_Percent_Seen = false;
sim_time_type DeviceParameterSet::pSLC_Read_Latency_ns = 0;
bool DeviceParameterSet::pSLC_Read_Latency_ns_Seen = false;
sim_time_type DeviceParameterSet::pSLC_Program_Latency_ns = 0;
bool DeviceParameterSet::pSLC_Program_Latency_ns_Seen = false;
sim_time_type DeviceParameterSet::pSLC_Erase_Latency_ns = 0;
bool DeviceParameterSet::pSLC_Erase_Latency_ns_Seen = false;
unsigned int DeviceParameterSet::pSLC_Max_Erase_Count = 0;
bool DeviceParameterSet::pSLC_Max_Erase_Count_Seen = false;
unsigned int DeviceParameterSet::pSLC_Fold_High_Watermark_Percent = 80;
unsigned int DeviceParameterSet::pSLC_Fold_Low_Watermark_Percent = 40;
bool DeviceParameterSet::pSLC_Idle_Fold_Enabled = true;
bool DeviceParameterSet::pSLC_Idle_Fold_Enabled_Seen = false;
unsigned int DeviceParameterSet::pSLC_Foldback_Reserve_Blocks_Per_Plane = 2;
unsigned int DeviceParameterSet::ZNS_Stripe_Channels = 1;
unsigned int DeviceParameterSet::ZNS_Stripe_Chips = 1;
unsigned int DeviceParameterSet::ZNS_Stripe_Dies = 1;
unsigned int DeviceParameterSet::ZNS_Stripe_Planes = 1;
unsigned int DeviceParameterSet::ZNS_Blocks_Per_Zone = 1;
unsigned int DeviceParameterSet::ZNS_Max_Open_Resources = 14;
unsigned int DeviceParameterSet::ZNS_Max_Active_Resources = 14;
unsigned int DeviceParameterSet::ZNS_Zone_Append_Size_Limit_KB = 128;
uint16_t DeviceParameterSet::IO_Queue_Depth = 1024;//For NVMe, it determines the size of the submission/completion queues; for SATA, it determines the size of NCQControlStructure
uint16_t DeviceParameterSet::Queue_Fetch_Size = 256;//This SSD's own NVMe host-interface consumer window; independent of any DPU in front of it
sim_time_type DeviceParameterSet::Host_Interface_Request_Processing_Delay = 0;//Controller request processing delay in nanoseconds
sim_time_type DeviceParameterSet::Host_PCIe_Propagation_Delay = Communication_Components::PCIE_PROPAGATION_DELAY_DEFAULT_NS;//Host-facing PCIe one-way flight time, nanoseconds
sim_time_type DeviceParameterSet::Write_Completion_Coalescing_Delay = 0;
uint16_t DeviceParameterSet::Write_Completion_Coalescing_Threshold = 0;
uint16_t DeviceParameterSet::Write_Completion_Coalescing_Min_InFlight = 2;
/* ADVANCED (DataCacheManagerFlashAdvanced) is retired from supported release
 * configurations -- see DataCacheManagerFlashAdvanced.h. SIMPLE is the only
 * supported mechanism and is now the default an omitted Caching_Mechanism
 * element resolves to (previously, omitting the element silently selected the
 * now-retired ADVANCED implementation). */
SSD_Components::Caching_Mechanism DeviceParameterSet::Caching_Mechanism = SSD_Components::Caching_Mechanism::SIMPLE;
SSD_Components::Cache_Sharing_Mode DeviceParameterSet::Data_Cache_Sharing_Mode = SSD_Components::Cache_Sharing_Mode::SHARED;//Data cache sharing among concurrently running I/O flows, if NVMe host interface is used
unsigned int DeviceParameterSet::Data_Cache_Capacity = 1024 * 1024 * 512;//Data cache capacity in bytes
unsigned int DeviceParameterSet::Data_Cache_DRAM_Row_Size = 8192;//The row size of DRAM in the data cache, the unit is bytes
unsigned int DeviceParameterSet::Data_Cache_DRAM_Data_Rate = 800;//Data access rate to access DRAM in the data cache, the unit is MT/s
unsigned int DeviceParameterSet::Data_Cache_DRAM_Data_Busrt_Size = 4;//The number of bytes that are transferred in one burst (it depends on the number of DRAM chips)
sim_time_type DeviceParameterSet::Data_Cache_DRAM_tRCD = 13;//tRCD parameter to access DRAM in the data cache, the unit is nano-seconds
sim_time_type DeviceParameterSet::Data_Cache_DRAM_tCL = 13;//tCL parameter to access DRAM in the data cache, the unit is nano-seconds
sim_time_type DeviceParameterSet::Data_Cache_DRAM_tRP = 13;//tRP parameter to access DRAM in the data cache, the unit is nano-seconds
double DeviceParameterSet::Data_Cache_Dirty_Writeback_High_Watermark = 0.8;
double DeviceParameterSet::Data_Cache_Dirty_Writeback_Low_Watermark = 0.6;
/* 2MiB: the same magnitude this project already assumes for controller
 * SRAM/DRAM-class space elsewhere (see CMT_Capacity's own identical default
 * and comment, two lines below). */
unsigned int DeviceParameterSet::Write_Staging_SRAM_Capacity = 2 * 1024 * 1024;
/* 8 GB/s: a representative, explicitly illustrative figure for on-controller
 * SRAM bandwidth (faster than this project's own existing DRAM timing
 * model's effective burst bandwidth, reflecting SRAM's typically lower
 * access latency than off-die DRAM) -- not tuned to any specific controller
 * datasheet, and not chosen to recover any particular experimental result. */
unsigned int DeviceParameterSet::Write_Staging_SRAM_Bandwidth_MBps = 8000;
unsigned int DeviceParameterSet::Write_Staging_DRAM_Capacity = 0;//disabled by default -- DRAM write staging is optional
SSD_Components::Flash_Address_Mapping_Type DeviceParameterSet::Address_Mapping = SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL;
bool DeviceParameterSet::Ideal_Mapping_Table = false;//If mapping is ideal, then all the mapping entries are found in the DRAM and there is no need to read mapping entries from flash
unsigned int DeviceParameterSet::CMT_Capacity = 2 * 1024 * 1024;//Size of SRAM/DRAM space that is used to cache address mapping table in bytes
SSD_Components::CMT_Sharing_Mode DeviceParameterSet::CMT_Sharing_Mode = SSD_Components::CMT_Sharing_Mode::SHARED;//How the entire CMT space is shared among concurrently running flows
SSD_Components::Flash_Plane_Allocation_Scheme_Type DeviceParameterSet::Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
SSD_Components::Flash_Scheduling_Type DeviceParameterSet::Transaction_Scheduling_Policy = SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER;
double DeviceParameterSet::Overprovisioning_Ratio = 0.07;//The ratio of spare space with respect to the whole available storage space of SSD
double DeviceParameterSet::GC_Exec_Threshold = 0.05;//The threshold for the ratio of free pages that used to trigger GC
SSD_Components::GC_Block_Selection_Policy_Type DeviceParameterSet::GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::RGA;
bool DeviceParameterSet::Use_Copyback_for_GC = false;
bool DeviceParameterSet::Preemptible_GC_Enabled = true;
double DeviceParameterSet::GC_Hard_Threshold = 0.005;//The hard gc execution threshold, used to stop preemptible gc execution
bool DeviceParameterSet::Dynamic_Wearleveling_Enabled = true;
bool DeviceParameterSet::Static_Wearleveling_Enabled = true;
unsigned int DeviceParameterSet::Static_Wearleveling_Threshold = 100;
sim_time_type DeviceParameterSet::Preferred_suspend_erase_time_for_read = 700000;//in nano-seconds
sim_time_type DeviceParameterSet::Preferred_suspend_erase_time_for_write = 700000;//in nano-seconds
sim_time_type DeviceParameterSet::Preferred_suspend_write_time_for_read = 100000;//in nano-seconds
unsigned int DeviceParameterSet::Flash_Channel_Count = 8;
unsigned int DeviceParameterSet::Flash_Channel_Width = 1;//Channel width in byte
unsigned int DeviceParameterSet::Channel_Transfer_Rate = 300;//MT/s
bool DeviceParameterSet::Channel_Transfer_Rate_Seen = false;
unsigned int DeviceParameterSet::Chip_No_Per_Channel = 4;
SSD_Components::ONFI_Protocol DeviceParameterSet::Flash_Comm_Protocol = SSD_Components::ONFI_Protocol::NVDDR2;
SSD_Components::ONFI_Revision DeviceParameterSet::Onfi_Revision = SSD_Components::ONFI_Revision::LEGACY;
SSD_Components::ONFI_Protocol_Mode DeviceParameterSet::Onfi_Protocol_Mode = SSD_Components::ONFI_Protocol_Mode::CONVENTIONAL;
bool DeviceParameterSet::Onfi_Protocol_Mode_Seen = false;
unsigned int DeviceParameterSet::Onfi_Timing_Mode = 0;
bool DeviceParameterSet::Onfi_Timing_Mode_Seen = false;
SSD_Components::ONFITimingOverrides DeviceParameterSet::Onfi_Overrides;
unsigned int DeviceParameterSet::Onfi_Column_Address_Cycles = 0;
bool DeviceParameterSet::Onfi_Column_Address_Cycles_Seen = false;
unsigned int DeviceParameterSet::Onfi_Row_Address_Cycles = 0;
bool DeviceParameterSet::Onfi_Row_Address_Cycles_Seen = false;
FlashParameterSet DeviceParameterSet::Flash_Parameters;

void DeviceParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "Device_Parameter_Set";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "Seed";
	std::string val = std::to_string(Seed);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Enabled_Preconditioning";
	val = (Enabled_Preconditioning ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Memory_Type";
	switch (Memory_Type) {
		case NVM::NVM_Type::FLASH:
			val = "FLASH";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "HostInterface_Type";
	switch (HostInterface_Type) {
		case HostInterface_Types::NVME:
			val = "NVME";
			break;
		case HostInterface_Types::SATA:
			val = "SATA";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "BlockManagementMode";
	switch (Block_Management_Mode) {
	case SSD_Components::BlockAllocationSchemeType::MultiStream:
		val = "MULTI_STREAM";
		break;
	case SSD_Components::BlockAllocationSchemeType::FDP:
		val = "FDP";
		break;
	case SSD_Components::BlockAllocationSchemeType::ZNS:
		val = "ZNS";
		break;
	default:
		break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeFDPEnabled";
	val = (NVMeFDPEnabled ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	/* M2.2 Checkpoint 1.  Gated on pSLC_Enabled, like ONFI_* below is gated on
	 * Flash_Comm_Protocol==NVLPDDR4: a config that never mentions pSLC must
	 * serialize to EXACTLY the pre-pSLC text, so its Physical_Configuration_
	 * Provenance digest (main.cpp) is unchanged -- emitting even
	 * `pSLC_Enabled=false` unconditionally would add a line no historical
	 * digest baseline (tests/kv/fast_gate.py, tests/moe) ever accounted for.
	 * Caught by that exact fast-gate escalation during this checkpoint's own
	 * regression pass; fixed here rather than by touching any baseline. */
	if (pSLC_Enabled) {
		attr = "pSLC_Enabled";
		val = "true";
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Reservation_Percent";
		val = std::to_string(pSLC_Reservation_Percent);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Read_Latency_ns";
		val = std::to_string(pSLC_Read_Latency_ns);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Program_Latency_ns";
		val = std::to_string(pSLC_Program_Latency_ns);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Erase_Latency_ns";
		val = std::to_string(pSLC_Erase_Latency_ns);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Max_Erase_Count";
		val = std::to_string(pSLC_Max_Erase_Count);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Fold_High_Watermark_Percent";
		val = std::to_string(pSLC_Fold_High_Watermark_Percent);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Fold_Low_Watermark_Percent";
		val = std::to_string(pSLC_Fold_Low_Watermark_Percent);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Idle_Fold_Enabled";
		val = (pSLC_Idle_Fold_Enabled ? "true" : "false");
		xmlwriter.WriteAttributeString(attr, val);

		attr = "pSLC_Foldback_Reserve_Blocks_Per_Plane";
		val = std::to_string(pSLC_Foldback_Reserve_Blocks_Per_Plane);
		xmlwriter.WriteAttributeString(attr, val);
	}

	attr = "NVMeFDPMode";
	switch (NVMeFDPMode) {
	case SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED:
		val = "INITIALLY_ISOLATED";
		break;
	case SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED:
		val = "PERSISTENTLY_ISOLATED";
		break;
	default:
		break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Stripe_Channels";
	val = std::to_string(ZNS_Stripe_Channels);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Stripe_Chips";
	val = std::to_string(ZNS_Stripe_Chips);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Stripe_Dies";
	val = std::to_string(ZNS_Stripe_Dies);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Stripe_Planes";
	val = std::to_string(ZNS_Stripe_Planes);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Blocks_Per_Zone";
	val = std::to_string(ZNS_Blocks_Per_Zone);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Max_Open_Resources";
	val = std::to_string(ZNS_Max_Open_Resources);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Max_Active_Resources";
	val = std::to_string(ZNS_Max_Active_Resources);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ZNS_Zone_Append_Size_Limit_KB";
	val = std::to_string(ZNS_Zone_Append_Size_Limit_KB);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "IO_Queue_Depth";
	val = std::to_string(IO_Queue_Depth);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Queue_Fetch_Size";
	val = std::to_string(Queue_Fetch_Size);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Host_Interface_Request_Processing_Delay";
	val = std::to_string(Host_Interface_Request_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Host_PCIe_Propagation_Delay";
	val = std::to_string(Host_PCIe_Propagation_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Completion_Coalescing_Delay";
	val = std::to_string(Write_Completion_Coalescing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Completion_Coalescing_Threshold";
	val = std::to_string(Write_Completion_Coalescing_Threshold);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Completion_Coalescing_Min_InFlight";
	val = std::to_string(Write_Completion_Coalescing_Min_InFlight);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Caching_Mechanism";
	switch (Caching_Mechanism) {
		case SSD_Components::Caching_Mechanism::SIMPLE:
			val = "SIMPLE";
			break;
		case SSD_Components::Caching_Mechanism::ADVANCED:
			val = "ADVANCED";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_Sharing_Mode";
	switch (Data_Cache_Sharing_Mode) {
		case SSD_Components::Cache_Sharing_Mode::SHARED:
			val = "SHARED";
			break;
		case SSD_Components::Cache_Sharing_Mode::EQUAL_PARTITIONING:
			val = "EQUAL_PARTITIONING";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_Capacity";
	val = std::to_string(Data_Cache_Capacity);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_Row_Size";
	val = std::to_string(Data_Cache_DRAM_Row_Size);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_Data_Rate";
	val = std::to_string(Data_Cache_DRAM_Data_Rate);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_Data_Busrt_Size";
	val = std::to_string(Data_Cache_DRAM_Data_Busrt_Size);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_tRCD";
	val = std::to_string(Data_Cache_DRAM_tRCD);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_tCL";
	val = std::to_string(Data_Cache_DRAM_tCL);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_DRAM_tRP";
	val = std::to_string(Data_Cache_DRAM_tRP);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Staging_SRAM_Capacity";
	val = std::to_string(Write_Staging_SRAM_Capacity);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Staging_SRAM_Bandwidth_MBps";
	val = std::to_string(Write_Staging_SRAM_Bandwidth_MBps);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Write_Staging_DRAM_Capacity";
	val = std::to_string(Write_Staging_DRAM_Capacity);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_Dirty_Writeback_High_Watermark";
	val = std::to_string(Data_Cache_Dirty_Writeback_High_Watermark);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_Dirty_Writeback_Low_Watermark";
	val = std::to_string(Data_Cache_Dirty_Writeback_Low_Watermark);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Address_Mapping";
	switch (Address_Mapping) {
		case SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL:
			val = "PAGE_LEVEL";
			break;
		case SSD_Components::Flash_Address_Mapping_Type::HYBRID:
			val = "HYBRID";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Ideal_Mapping_Table";
	val = (Ideal_Mapping_Table ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);
	
	attr = "CMT_Capacity";
	val = std::to_string(CMT_Capacity);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "CMT_Sharing_Mode";
	switch (CMT_Sharing_Mode) {
		case SSD_Components::CMT_Sharing_Mode::SHARED:
			val = "SHARED";
			break;
		case SSD_Components::CMT_Sharing_Mode::EQUAL_SIZE_PARTITIONING:
			val = "EQUAL_SIZE_PARTITIONING";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Plane_Allocation_Scheme";
	switch (Plane_Allocation_Scheme) {
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CDPW:
			val = "CDPW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CDWP:
			val = "CDWP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CPDW:
			val = "CPDW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CPWD:
			val = "CPWD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP:
			val = "CWDP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWPD:
			val = "CWPD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DCPW:
			val = "DCPW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DCWP:
			val = "DCWP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DPCW:
			val = "DPCW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DPWC:
			val = "DPWC";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DWCP:
			val = "DWCP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::DWPC:
			val = "DWPC";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PCDW:
			val = "PCDW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PCWD:
			val = "PCWD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PDCW:
			val = "PDCW";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PDWC:
			val = "PDWC";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PWCD:
			val = "PWCD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::PWDC:
			val = "PWDC";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WCDP:
			val = "WCDP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WCPD:
			val = "WCPD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WDCP:
			val = "WDCP";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WDPC:
			val = "WDPC";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WPCD:
			val = "WPCD";
			break;
		case SSD_Components::Flash_Plane_Allocation_Scheme_Type::WPDC:
			val = "WPDC";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Transaction_Scheduling_Policy";
	switch (Transaction_Scheduling_Policy) {
		case SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER:
			val = "OUT_OF_ORDER";
			break;
		case SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER:
			val = "PRIORITY_OUT_OF_ORDER";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Overprovisioning_Ratio";
	val = std::to_string(Overprovisioning_Ratio);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "GC_Exec_Threshold";
	val = std::to_string(GC_Exec_Threshold);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "GC_Block_Selection_Policy";
	switch (GC_Block_Selection_Policy) {
		case SSD_Components::GC_Block_Selection_Policy_Type::GREEDY:
			val = "GREEDY";
			break;
		case SSD_Components::GC_Block_Selection_Policy_Type::RGA:
			val = "RGA";
			break;
		case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM:
			val = "RANDOM";
			break;
		case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_P:
			val = "RANDOM_P";
			break;
		case SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_PP:
			val = "RANDOM_PP";
			break;
		case SSD_Components::GC_Block_Selection_Policy_Type::FIFO:
			val = "FIFO";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);
	
	attr = "Use_Copyback_for_GC";
	val = (Use_Copyback_for_GC ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Preemptible_GC_Enabled";
	val = (Preemptible_GC_Enabled ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "GC_Hard_Threshold";
	val = std::to_string(GC_Hard_Threshold);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Dynamic_Wearleveling_Enabled";
	val = (Dynamic_Wearleveling_Enabled ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Static_Wearleveling_Enabled";
	val = (Static_Wearleveling_Enabled ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);
	
	attr = "Static_Wearleveling_Threshold";
	val = std::to_string(Static_Wearleveling_Threshold);
	xmlwriter.WriteAttributeString(attr, val);
	
	attr = "Preferred_suspend_erase_time_for_read";
	val = std::to_string(Preferred_suspend_erase_time_for_read);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Preferred_suspend_erase_time_for_write";
	val = std::to_string(Preferred_suspend_erase_time_for_write);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Preferred_suspend_write_time_for_read";
	val = std::to_string(Preferred_suspend_write_time_for_read);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Flash_Channel_Count";
	val = std::to_string(Flash_Channel_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Flash_Channel_Width";
	val = std::to_string(Flash_Channel_Width);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Channel_Transfer_Rate";
	val = std::to_string(Channel_Transfer_Rate);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Chip_No_Per_Channel";
	val = std::to_string(Chip_No_Per_Channel);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Flash_Comm_Protocol";
	switch (Flash_Comm_Protocol) {
		case SSD_Components::ONFI_Protocol::NVDDR2:
			val = "NVDDR2";
			break;
		case SSD_Components::ONFI_Protocol::NVLPDDR4:
			val = "NVLPDDR4";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	/* M1.2c.  Emitted ONLY when Flash_Comm_Protocol=NVLPDDR4, so that every
	 * configuration that does not opt into ONFI 5.0/6.0 timing -- which is every
	 * configuration that predates this checkpoint, and every existing test
	 * fixture -- serializes (and therefore digests) BYTE-IDENTICALLY to before.
	 * This is a stricter guarantee than "legacy behavior is preserved": legacy
	 * provenance is preserved too, so no existing pinned digest or
	 * Schema_Version literal needed to change. A run that does select NVLPDDR4
	 * gets a new, additive block recording exactly what it resolved;
	 * documented as the permitted provenance difference this introduces.
	 * ValidateAndAbortOnError guarantees Onfi_Revision is non-LEGACY whenever
	 * Flash_Comm_Protocol is NVLPDDR4 and vice versa, so either condition would
	 * gate correctly here; Flash_Comm_Protocol is used because it is the field
	 * requirement 5 names first ("interface family"). */
	if (Flash_Comm_Protocol == SSD_Components::ONFI_Protocol::NVLPDDR4) {
		attr = "ONFI_Revision";
		val = SSD_Components::ONFITiming::RevisionName(Onfi_Revision);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "ONFI_Protocol_Mode";
		val = SSD_Components::ONFITiming::ProtocolModeName(Onfi_Protocol_Mode);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "ONFI_Timing_Mode";
		val = std::to_string(Onfi_Timing_Mode);
		xmlwriter.WriteAttributeString(attr, val);

		/* M1.4d.  Both fields are already resolved (reference default or
		 * explicit override) by ValidateAndAbortOnError before this ever
		 * runs; _Seen still distinguishes which one it was, for the
		 * provenance disclosure's own sake -- see Physical_Configuration_
		 * Provenance's ONFI_Address_Cycles_Source attribute in main.cpp. */
		attr = "ONFI_Column_Address_Cycles";
		val = std::to_string(Onfi_Column_Address_Cycles);
		xmlwriter.WriteAttributeString(attr, val);

		attr = "ONFI_Row_Address_Cycles";
		val = std::to_string(Onfi_Row_Address_Cycles);
		xmlwriter.WriteAttributeString(attr, val);

		SSD_Components::ONFITimingMode resolved_mode;
		if (SSD_Components::ONFITiming::ModeInfo(Onfi_Timing_Mode, resolved_mode)) {
			attr = "ONFI_Resolved_Rate_MTps";
			val = std::to_string(resolved_mode.Rate_MTps);
			xmlwriter.WriteAttributeString(attr, val);
		}

		for (int i = 0; i < SSD_Components::ONFITimingOverrides::ParamCount; i++) {
			if (!Onfi_Overrides.Present[i]) {
				continue;
			}
			attr = std::string("ONFI_Override_") + SSD_Components::ONFITimingOverrides::Name((SSD_Components::ONFITimingParam)i);
			val = std::to_string(Onfi_Overrides.Value[i]);
			xmlwriter.WriteAttributeString(attr, val);
		}
	}

	Flash_Parameters.SerializeToXml(xmlwriter);

	xmlwriter.WriteCloseTag();
}

void DeviceParameterSet::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	/* Scalars only: Flash_Parameter_Set is a structural block, not a value. */
	static const std::set<std::string> kDeviceScalars = {
		"Address_Mapping", "BlockManagementMode", "CMT_Capacity", "CMT_Sharing_Mode",
		"Caching_Mechanism", "Channel_Transfer_Rate", "Chip_No_Per_Channel", "Data_Cache_Capacity",
		"Data_Cache_DRAM_Data_Busrt_Size", "Data_Cache_DRAM_Data_Rate", "Data_Cache_DRAM_Row_Size",
		"Data_Cache_DRAM_tCL", "Data_Cache_DRAM_tRCD", "Data_Cache_DRAM_tRP",
		"Data_Cache_Dirty_Writeback_High_Watermark", "Data_Cache_Dirty_Writeback_Low_Watermark",
		"Data_Cache_Sharing_Mode", "Dynamic_Wearleveling_Enabled", "Enabled_Preconditioning",
		"Flash_Channel_Count", "Flash_Channel_Width", "Flash_Comm_Protocol",
		"ONFI_Revision", "ONFI_Protocol_Mode", "ONFI_Timing_Mode",
		"ONFI_Column_Address_Cycles", "ONFI_Row_Address_Cycles",
		"ONFI_Override_t_RC", "ONFI_Override_t_DSC", "ONFI_Override_t_DBSY", "ONFI_Override_t_CS",
		"ONFI_Override_t_RR", "ONFI_Override_t_WB", "ONFI_Override_t_WC", "ONFI_Override_t_ADL",
		"ONFI_Override_t_CALS", "ONFI_Override_t_DQSRE", "ONFI_Override_t_RPRE", "ONFI_Override_t_RHW",
		"ONFI_Override_t_CCS", "ONFI_Override_t_WPST", "ONFI_Override_t_WPSTH",
		"GC_Block_Selection_Policy", "GC_Exec_Threshold", "GC_Hard_Threshold", "HostInterface_Type",
		"Host_Interface_Request_Processing_Delay", "Host_PCIe_Propagation_Delay", "IO_Queue_Depth",
		"Ideal_Mapping_Table", "Memory_Type", "NVMeFDPEnabled", "NVMeFDPMode",
		"Overprovisioning_Ratio", "Plane_Allocation_Scheme", "Preemptible_GC_Enabled",
		"pSLC_Enabled", "pSLC_Reservation_Percent", "pSLC_Read_Latency_ns",
		"pSLC_Program_Latency_ns", "pSLC_Erase_Latency_ns", "pSLC_Max_Erase_Count",
		"pSLC_Fold_High_Watermark_Percent", "pSLC_Fold_Low_Watermark_Percent",
		"pSLC_Idle_Fold_Enabled", "pSLC_Foldback_Reserve_Blocks_Per_Plane",
		"Prefered_suspend_erase_time_for_read", "Preferred_suspend_erase_time_for_read",
		"Preferred_suspend_erase_time_for_write", "Preferred_suspend_write_time_for_read",
		"Queue_Fetch_Size", "Seed", "Static_Wearleveling_Enabled", "Static_Wearleveling_Threshold",
		"Transaction_Scheduling_Policy", "Use_Copyback_for_GC", "Write_Completion_Coalescing_Delay",
		"Write_Completion_Coalescing_Min_InFlight", "Write_Completion_Coalescing_Threshold",
		"ZNS_Blocks_Per_Zone", "ZNS_Max_Active_Resources", "ZNS_Max_Open_Resources",
		"ZNS_Stripe_Channels", "ZNS_Stripe_Chips", "ZNS_Stripe_Dies", "ZNS_Stripe_Planes",
		"ZNS_Zone_Append_Size_Limit_KB"
	};
	Utils::WarnOnDuplicateXmlElements(node, "Device_Parameter_Set", kDeviceScalars);
	/* N-56.  `Preferred_suspend_erase_time_for_read` is the canonical key: it is the
	 * field's own name, the spelling the serializer emits, the spelling both of its
	 * sibling suspension keys use, the spelling the README documents, and the spelling
	 * every shipped configuration carries.  The parser recognised only the misspelled
	 * `Prefered_...`, so MQSim could not read back the key it writes itself and a
	 * canonical non-default value was silently discarded.  The misspelling is kept as an
	 * undocumented input alias because an out-of-tree configuration may rely on it --
	 * nothing in this repository ever emitted it -- and the canonical spelling takes
	 * precedence WHATEVER THE DOCUMENT ORDER.  That is why this flag exists rather than
	 * two independent branches: with two branches the winner would be whichever element
	 * came last, which is an artefact of the loop and not a contract. */
	bool canonical_suspend_erase_time_for_read_seen = false;
	try
	{
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Seed") == 0) {
				std::string val = param->value();
				Seed = std::stoi(val);
			} else if (strcmp(param->name(), "Enabled_Preconditioning") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Enabled_Preconditioning = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Memory_Type") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "FLASH") == 0)
					Memory_Type = NVM::NVM_Type::FLASH;
				else PRINT_ERROR("Unknown NVM type specified in the SSD configuration file")
			} else if (strcmp(param->name(), "HostInterface_Type") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "NVME") == 0) {
					HostInterface_Type = HostInterface_Types::NVME;
				} else if (strcmp(val.c_str(), "SATA") == 0) {
					HostInterface_Type = HostInterface_Types::SATA;
				} else {
					PRINT_ERROR("Unknown host interface type specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "BlockManagementMode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (val == "MULTI_STREAM" || val == "MULTISTREAM") {
					Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::MultiStream;
				} else if (val == "FDP") {
					Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::FDP;
				} else if (val == "ZNS") {
					Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::ZNS;
				} else {
					PRINT_ERROR("Unknown BlockManagementMode '" << val << "' in the SSD configuration file; expected one of MULTI_STREAM | FDP | ZNS")
				}
			} else if (strcmp(param->name(), "NVMeFDPEnabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				NVMeFDPEnabled = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "pSLC_Enabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				pSLC_Enabled = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "pSLC_Reservation_Percent") == 0) {
				pSLC_Reservation_Percent = (unsigned int)std::stoul(param->value());
				pSLC_Reservation_Percent_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Read_Latency_ns") == 0) {
				pSLC_Read_Latency_ns = (sim_time_type)std::stoll(param->value());
				pSLC_Read_Latency_ns_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Program_Latency_ns") == 0) {
				pSLC_Program_Latency_ns = (sim_time_type)std::stoll(param->value());
				pSLC_Program_Latency_ns_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Erase_Latency_ns") == 0) {
				pSLC_Erase_Latency_ns = (sim_time_type)std::stoll(param->value());
				pSLC_Erase_Latency_ns_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Max_Erase_Count") == 0) {
				pSLC_Max_Erase_Count = (unsigned int)std::stoul(param->value());
				pSLC_Max_Erase_Count_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Fold_High_Watermark_Percent") == 0) {
				pSLC_Fold_High_Watermark_Percent = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "pSLC_Fold_Low_Watermark_Percent") == 0) {
				pSLC_Fold_Low_Watermark_Percent = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "pSLC_Idle_Fold_Enabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				pSLC_Idle_Fold_Enabled = (val.compare("FALSE") == 0 ? false : true);
				pSLC_Idle_Fold_Enabled_Seen = true;
			} else if (strcmp(param->name(), "pSLC_Foldback_Reserve_Blocks_Per_Plane") == 0) {
				pSLC_Foldback_Reserve_Blocks_Per_Plane = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Stripe_Channels") == 0) {
				ZNS_Stripe_Channels = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Stripe_Chips") == 0) {
				ZNS_Stripe_Chips = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Stripe_Dies") == 0) {
				ZNS_Stripe_Dies = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Stripe_Planes") == 0) {
				ZNS_Stripe_Planes = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Blocks_Per_Zone") == 0) {
				ZNS_Blocks_Per_Zone = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Max_Open_Resources") == 0) {
				ZNS_Max_Open_Resources = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Max_Active_Resources") == 0) {
				ZNS_Max_Active_Resources = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Zone_Append_Size_Limit_KB") == 0) {
				ZNS_Zone_Append_Size_Limit_KB = (unsigned int)std::stoul(param->value());
			} else if (strcmp(param->name(), "NVMeFDPMode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "INITIALLY_ISOLATED") == 0) {
					NVMeFDPMode = SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED;
				}
				else if (strcmp(val.c_str(), "PERSISTENTLY_ISOLATED") == 0) {
					NVMeFDPMode = SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED;
				}
				else {
					PRINT_ERROR("Unknown NVMe FDP Mode specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "IO_Queue_Depth") == 0) {
				IO_Queue_Depth = ParseBoundedUInt16(param->value(), "IO_Queue_Depth");
			} else if (strcmp(param->name(), "Queue_Fetch_Size") == 0) {
				/* This is the SSD's own NVMe host-interface consumer window --
				 * independent of, and not to be confused with, any DPU in front of
				 * it (DPUParameterSet's own queue-fetch-size setting). A value of 1
				 * is a legitimate, previously-valid configuration and remains so. */
				Queue_Fetch_Size = ParseBoundedUInt16(param->value(), "Queue_Fetch_Size");
			} else if (strcmp(param->name(), "Host_Interface_Request_Processing_Delay") == 0) {
				Host_Interface_Request_Processing_Delay = Communication_Components::ParseBoundedDelayNs(
					param->value(), "Host_Interface_Request_Processing_Delay");
			} else if (strcmp(param->name(), "Host_PCIe_Propagation_Delay") == 0) {
				Host_PCIe_Propagation_Delay = Communication_Components::ParseBoundedDelayNs(
					param->value(), "Host_PCIe_Propagation_Delay");
			} else if (strcmp(param->name(), "Write_Completion_Coalescing_Delay") == 0) {
				Write_Completion_Coalescing_Delay = Communication_Components::ParseBoundedDelayNs(
					param->value(), "Write_Completion_Coalescing_Delay");
			} else if (strcmp(param->name(), "Write_Completion_Coalescing_Threshold") == 0) {
				/* 0 is documented as "disables" (see the field's own declaration) --
				 * a real configuration, not an error, so allowZero=true here only. */
				Write_Completion_Coalescing_Threshold = ParseBoundedUInt16(
					param->value(), "Write_Completion_Coalescing_Threshold", /*allowZero=*/true);
			} else if (strcmp(param->name(), "Write_Completion_Coalescing_Min_InFlight") == 0) {
				Write_Completion_Coalescing_Min_InFlight = ParseBoundedUInt16(
					param->value(), "Write_Completion_Coalescing_Min_InFlight", /*allowZero=*/true);
			} else if (strcmp(param->name(), "Caching_Mechanism") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "SIMPLE") == 0) {
					Caching_Mechanism = SSD_Components::Caching_Mechanism::SIMPLE;
				} else if (strcmp(val.c_str(), "ADVANCED") == 0) {
					PRINT_ERROR("Caching_Mechanism=ADVANCED (DataCacheManagerFlashAdvanced) is retired "
						"from supported release configurations; use SIMPLE, or omit "
						"Caching_Mechanism entirely to accept the SIMPLE default")
				} else {
					PRINT_ERROR("Unknown data caching mechanism specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Data_Cache_Sharing_Mode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "SHARED") == 0) {
					Data_Cache_Sharing_Mode = SSD_Components::Cache_Sharing_Mode::SHARED;
				} else if (strcmp(val.c_str(), "EQUAL_PARTITIONING") == 0) {
					Data_Cache_Sharing_Mode = SSD_Components::Cache_Sharing_Mode::EQUAL_PARTITIONING;
				} else {
					PRINT_ERROR("Unknown data cache sharing mode specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Data_Cache_Capacity") == 0) {
				std::string val = param->value();
				Data_Cache_Capacity = std::stoul(val);
			} else if (strcmp(param->name(), "Data_Cache_DRAM_Row_Size") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Row_Size = std::stoul(val);
				if (Data_Cache_DRAM_Row_Size == 0) {
					PRINT_ERROR("Data_Cache_DRAM_Row_Size must be positive; got '" << val << "'")
				}
			} else if (strcmp(param->name(), "Data_Cache_DRAM_Data_Rate") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Data_Rate = std::stoul(val);
				/* Utils::EstimateDramAccessTime's dram_burst_transfer_time_ddr is
				 * ONE_SECOND / (Data_Cache_DRAM_Data_Rate * 1e6) -- a zero rate
				 * divides by zero (producing +inf as a double), which then
				 * poisons every DRAM access-time estimate for the life of the
				 * device, including casting that +inf to sim_time_type, which is
				 * undefined behavior. Caught here, before any such cast happens. */
				if (Data_Cache_DRAM_Data_Rate == 0) {
					PRINT_ERROR("Data_Cache_DRAM_Data_Rate must be positive; got '" << val << "'")
				}
			} else if (strcmp(param->name(), "Data_Cache_DRAM_Data_Busrt_Size") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Data_Busrt_Size = std::stoul(val);
				/* Utils::EstimateDramAccessTime divides the requested transfer size
				 * by this value directly (integer division); zero is a division by
				 * zero there, not merely a degenerate result. */
				if (Data_Cache_DRAM_Data_Busrt_Size == 0) {
					PRINT_ERROR("Data_Cache_DRAM_Data_Busrt_Size must be positive; got '" << val << "'")
				}
			} else if (strcmp(param->name(), "Data_Cache_DRAM_tRCD") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_tRCD = std::stoul(val);
			} else if (strcmp(param->name(), "Data_Cache_DRAM_tCL") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_tCL = std::stoul(val);
		} else if (strcmp(param->name(), "Data_Cache_DRAM_tRP") == 0) {
			std::string val = param->value();
			Data_Cache_DRAM_tRP = std::stoul(val);
		} else if (strcmp(param->name(), "Write_Staging_SRAM_Capacity") == 0) {
				std::string val = param->value();
				Write_Staging_SRAM_Capacity = std::stoul(val);
			} else if (strcmp(param->name(), "Write_Staging_SRAM_Bandwidth_MBps") == 0) {
				std::string val = param->value();
				Write_Staging_SRAM_Bandwidth_MBps = std::stoul(val);
				if (Write_Staging_SRAM_Bandwidth_MBps == 0) {
					PRINT_ERROR("Write_Staging_SRAM_Bandwidth_MBps must be positive; got '" << val << "'")
				}
			} else if (strcmp(param->name(), "Write_Staging_DRAM_Capacity") == 0) {
				std::string val = param->value();
				Write_Staging_DRAM_Capacity = std::stoul(val);
			} else if (strcmp(param->name(), "Data_Cache_Dirty_Writeback_High_Watermark") == 0) {
			std::string val = param->value();
			Data_Cache_Dirty_Writeback_High_Watermark = std::stod(val);
			if (!std::isfinite(Data_Cache_Dirty_Writeback_High_Watermark)) {
				PRINT_ERROR("Data_Cache_Dirty_Writeback_High_Watermark must be a finite number; got '" << val << "'")
			}
		} else if (strcmp(param->name(), "Data_Cache_Dirty_Writeback_Low_Watermark") == 0) {
			std::string val = param->value();
			Data_Cache_Dirty_Writeback_Low_Watermark = std::stod(val);
			if (!std::isfinite(Data_Cache_Dirty_Writeback_Low_Watermark)) {
				PRINT_ERROR("Data_Cache_Dirty_Writeback_Low_Watermark must be a finite number; got '" << val << "'")
			}
		} else if (strcmp(param->name(), "Address_Mapping") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "PAGE_LEVEL") == 0) {
					Address_Mapping = SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL;
				} else if (strcmp(val.c_str(), "HYBRID") == 0) {
					PRINT_ERROR("Address_Mapping=HYBRID is rejected: AddressMappingUnitHybrid is "
						"incomplete and is not a supported release configuration; use PAGE_LEVEL")
				} else {
					PRINT_ERROR("Unknown address mapping type specified in the SSD configuration file")
				}
			}
			else if (strcmp(param->name(), "Ideal_Mapping_Table") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (val == "TRUE") {
					Ideal_Mapping_Table = true;
				} else if (val == "FALSE") {
					Ideal_Mapping_Table = false;
				} else {
					PRINT_ERROR("Ideal_Mapping_Table must be exactly 'true' or 'false' (case-insensitive); got '" << param->value() << "'")
				}
			} else if (strcmp(param->name(), "CMT_Capacity") == 0) {
				std::string val = param->value();
				if (!val.empty() && val[0] == '-') {
					PRINT_ERROR("CMT_Capacity must be a nonnegative byte count; got '" << val << "'")
				}
				CMT_Capacity = std::stoul(val);
			} else if (strcmp(param->name(), "CMT_Sharing_Mode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "SHARED") == 0) {
					CMT_Sharing_Mode = SSD_Components::CMT_Sharing_Mode::SHARED;
				} else if (strcmp(val.c_str(), "EQUAL_PARTITIONING") == 0) {
					CMT_Sharing_Mode = SSD_Components::CMT_Sharing_Mode::EQUAL_SIZE_PARTITIONING;
				} else {
					PRINT_ERROR("Unknown CMT sharing mode specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Plane_Allocation_Scheme") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "CDPW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CDPW;
				} else if (strcmp(val.c_str(), "CDWP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CDWP;
				} else if (strcmp(val.c_str(), "CPDW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CPDW;
				} else if (strcmp(val.c_str(), "CPWD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CPWD;
				} else if (strcmp(val.c_str(), "CWDP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
				} else if (strcmp(val.c_str(), "CWPD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWPD;
				} else if (strcmp(val.c_str(), "DCPW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DCPW;
				} else if (strcmp(val.c_str(), "DCWP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DCWP;
				} else if (strcmp(val.c_str(), "DPCW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DPCW;
				} else if (strcmp(val.c_str(), "DPWC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DPWC;
				} else if (strcmp(val.c_str(), "DWCP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DWCP;
				} else if (strcmp(val.c_str(), "DWPC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::DWPC;
				} else if (strcmp(val.c_str(), "PCDW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PCDW;
				} else if (strcmp(val.c_str(), "PCWD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PCWD;
				} else if (strcmp(val.c_str(), "PDCW") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PDCW;
				} else if (strcmp(val.c_str(), "PDWC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PDWC;
				} else if (strcmp(val.c_str(), "PWCD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PWCD;
				} else if (strcmp(val.c_str(), "PWDC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::PWDC;
				} else if (strcmp(val.c_str(), "WCDP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WCDP;
				} else if (strcmp(val.c_str(), "WCPD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WCPD;
				} else if (strcmp(val.c_str(), "WDCP") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WDCP;
				} else if (strcmp(val.c_str(), "WDPC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WDPC;
				} else if (strcmp(val.c_str(), "WPCD") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WPCD;
				} else if (strcmp(val.c_str(), "WPDC") == 0) {
					Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::WPDC;
				} else {
					PRINT_ERROR("Unknown plane allocation scheme type specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Transaction_Scheduling_Policy") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "OUT_OF_ORDER") == 0) {
					Transaction_Scheduling_Policy = SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER;
				}
				else if (strcmp(val.c_str(), "PRIORITY_OUT_OF_ORDER") == 0)
				{
					Transaction_Scheduling_Policy = SSD_Components::Flash_Scheduling_Type::PRIORITY_OUT_OF_ORDER;
				}
				else {
					PRINT_ERROR("Unknown transaction scheduling type specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Overprovisioning_Ratio") == 0) {
				std::string val = param->value();
				Overprovisioning_Ratio = std::stod(val);
				if(Overprovisioning_Ratio < 0.05) {
					PRINT_MESSAGE("The specified overprovisioning ratio is too small. The simluation may not run correctly.")
				}
			} else if (strcmp(param->name(), "GC_Exec_Threshold") == 0) {
				std::string val = param->value();
				GC_Exec_Threshold = std::stod(val);
			} else if (strcmp(param->name(), "GC_Block_Selection_Policy") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "GREEDY") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::GREEDY;
				} else if (strcmp(val.c_str(), "RGA") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::RGA;
				} else if (strcmp(val.c_str(), "RANDOM") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::RANDOM;
				} else if (strcmp(val.c_str(), "RANDOM_P") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_P;
				} else if (strcmp(val.c_str(), "RANDOM_PP") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::RANDOM_PP;
				} else if (strcmp(val.c_str(), "FIFO") == 0) {
					GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::FIFO;
				} else {
					PRINT_ERROR("Unknown GC block selection policy specified in the SSD configuration file")
				}
			} else if (strcmp(param->name(), "Use_Copyback_for_GC") == 0) {
					std::string val = param->value();
					std::transform(val.begin(), val.end(), val.begin(), ::toupper);
					Use_Copyback_for_GC = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Preemptible_GC_Enabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Preemptible_GC_Enabled = (val.compare("FALSE") == 0? false : true);
			} else if (strcmp(param->name(), "GC_Hard_Threshold") == 0) {
				std::string val = param->value();
				GC_Hard_Threshold = std::stod(val);
			} else if (strcmp(param->name(), "Dynamic_Wearleveling_Enabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Dynamic_Wearleveling_Enabled = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Static_Wearleveling_Enabled") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Static_Wearleveling_Enabled = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Static_Wearleveling_Threshold") == 0) {
				std::string val = param->value();
				Static_Wearleveling_Threshold = std::stoul(val);
			} else if (strcmp(param->name(), "Preferred_suspend_erase_time_for_read") == 0) {
				std::string val = param->value();
				Preferred_suspend_erase_time_for_read = std::stoull(val);
				canonical_suspend_erase_time_for_read_seen = true;
			} else if (strcmp(param->name(), "Prefered_suspend_erase_time_for_read") == 0) {
				// Legacy alias, deliberately undocumented.  It loses to the canonical
				// spelling in either order: a canonical element already seen sets the flag
				// and this assignment is skipped, and one seen later simply overwrites.
				if (!canonical_suspend_erase_time_for_read_seen) {
					std::string val = param->value();
					Preferred_suspend_erase_time_for_read = std::stoull(val);
				}
			} else if (strcmp(param->name(), "Preferred_suspend_erase_time_for_write") == 0) {
				std::string val = param->value();
				Preferred_suspend_erase_time_for_write = std::stoull(val);
			} else if (strcmp(param->name(), "Preferred_suspend_write_time_for_read") == 0) {
				std::string val = param->value();
				Preferred_suspend_write_time_for_read = std::stoull(val);
			} else if (strcmp(param->name(), "Flash_Channel_Count") == 0) {
				std::string val = param->value();
				Flash_Channel_Count = std::stoul(val);
			} else if (strcmp(param->name(), "Flash_Channel_Width") == 0) {
				std::string val = param->value();
				Flash_Channel_Width = std::stoul(val);
			} else if (strcmp(param->name(), "Channel_Transfer_Rate") == 0) {
				std::string val = param->value();
				Channel_Transfer_Rate = std::stoul(val);
				Channel_Transfer_Rate_Seen = true;
			} else if (strcmp(param->name(), "Chip_No_Per_Channel") == 0) {
				std::string val = param->value();
				Chip_No_Per_Channel = std::stoul(val);
			} else if (strcmp(param->name(), "Flash_Comm_Protocol") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "NVDDR2") == 0) {
					Flash_Comm_Protocol = SSD_Components::ONFI_Protocol::NVDDR2;
				} else if (strcmp(val.c_str(), "NVLPDDR4") == 0) {
					Flash_Comm_Protocol = SSD_Components::ONFI_Protocol::NVLPDDR4;
				} else {
					PRINT_ERROR("Unknown flash communication protocol type specified in the SSD configuration file. "
						"Recognized values: NVDDR2 (legacy), NVLPDDR4 (ONFI 5.0/6.0 NV-LPDDR4; also set ONFI_Revision).")
				}
			} else if (strcmp(param->name(), "ONFI_Revision") == 0) {
				std::string val = param->value();
				if (!SSD_Components::ONFITiming::RevisionFromString(val, Onfi_Revision)) {
					PRINT_ERROR("Unknown ONFI_Revision '" << val << "' in the SSD configuration file. "
						"Recognized values: LEGACY, ONFI_5_0, ONFI_6_0.")
				}
			} else if (strcmp(param->name(), "ONFI_Protocol_Mode") == 0) {
				std::string val = param->value();
				if (!SSD_Components::ONFITiming::ProtocolModeFromString(val, Onfi_Protocol_Mode)) {
					PRINT_ERROR("Unknown ONFI_Protocol_Mode '" << val << "' in the SSD configuration file. "
						"Recognized values: CONVENTIONAL, SCA.")
				}
				Onfi_Protocol_Mode_Seen = true;
			} else if (strcmp(param->name(), "ONFI_Timing_Mode") == 0) {
				std::string val = param->value();
				Onfi_Timing_Mode = std::stoul(val);
				Onfi_Timing_Mode_Seen = true;
			} else if (strcmp(param->name(), "ONFI_Column_Address_Cycles") == 0) {
				std::string val = param->value();
				Onfi_Column_Address_Cycles = std::stoul(val);
				Onfi_Column_Address_Cycles_Seen = true;
			} else if (strcmp(param->name(), "ONFI_Row_Address_Cycles") == 0) {
				std::string val = param->value();
				Onfi_Row_Address_Cycles = std::stoul(val);
				Onfi_Row_Address_Cycles_Seen = true;
			} else {
				SSD_Components::ONFITimingParam override_param;
				if (SSD_Components::ONFITimingOverrides::ParamFromOverrideElement(param->name(), override_param)) {
					std::string val = param->value();
					Onfi_Overrides.Set(override_param, std::stod(val));
				}
			}
			if (strcmp(param->name(), "Flash_Parameter_Set") == 0)
			{
				Flash_Parameters.DeserializeFromXml(param);
			}
		}
		/* Checked after the full parse loop, since attribute order in the XML is
		 * not guaranteed: a non-ideal (real) mapping table needs at least a
		 * nonzero byte budget to be anything but a configuration mistake -- the
		 * geometry-dependent "does this capacity actually resolve to at least
		 * one usable entry" check lives in AddressMappingUnitPageLevel, where
		 * the per-entry size is actually known. */
		if (!Ideal_Mapping_Table && CMT_Capacity == 0) {
			PRINT_ERROR("CMT_Capacity must be positive when Ideal_Mapping_Table is false")
		}
		/* Geometry relationship Utils::EstimateDramAccessTime's own multi-row
		 * branch relies on: it divides dram_row_size by
		 * Data_Cache_DRAM_Data_Busrt_Size to get a per-row burst count. A burst
		 * larger than the row it bursts within makes that count truncate to
		 * zero, silently producing a transfer time of zero for every multi-row
		 * access -- a wrong model result, not merely an unusual one, and the
		 * one geometry relationship this timing model actually requires.
		 * Checked here (both fields are already individually validated
		 * positive above, so this is purely their ratio) rather than only
		 * inside the estimator, so a misconfiguration is caught before any
		 * workload runs. Unconditional, like the two individual checks above:
		 * DataCacheManagerFlashSimple's DRAM model is constructed whenever
		 * Caching_Mechanism=SIMPLE, regardless of any stream's own
		 * Device_Level_Data_Caching_Mode. */
		if (Data_Cache_DRAM_Data_Busrt_Size > Data_Cache_DRAM_Row_Size) {
			PRINT_ERROR("Data_Cache_DRAM_Data_Busrt_Size (" << Data_Cache_DRAM_Data_Busrt_Size
				<< ") must not exceed Data_Cache_DRAM_Row_Size (" << Data_Cache_DRAM_Row_Size
				<< "); a burst larger than a row makes the DRAM timing model's "
				"per-row burst count truncate to zero")
		}
		/* Dirty-writeback watermarks are fractions of cache capacity
		 * (triggerProactiveWriteback multiplies each by the cache's own page
		 * count); 0 <= Low < High <= 1 is the only reading under which "start
		 * writeback at the high mark, stop at the low mark" is coherent. Both
		 * individual finiteness checks already ran at parse time above; this
		 * is purely their relationship, checked after the full parse loop
		 * since XML attribute order is not guaranteed. */
		if (Data_Cache_Dirty_Writeback_Low_Watermark < 0.0 || Data_Cache_Dirty_Writeback_High_Watermark > 1.0
			|| !(Data_Cache_Dirty_Writeback_Low_Watermark < Data_Cache_Dirty_Writeback_High_Watermark)) {
			PRINT_ERROR("Data_Cache_Dirty_Writeback_Low_Watermark (" << Data_Cache_Dirty_Writeback_Low_Watermark
				<< ") and Data_Cache_Dirty_Writeback_High_Watermark (" << Data_Cache_Dirty_Writeback_High_Watermark
				<< ") must satisfy 0 <= Low < High <= 1")
		}
	}
	catch (...)
	{
		PRINT_ERROR("Error in Device_Parameter_Set!")
	}
}

namespace
{
	// Returns true iff (numerator % denominator == 0) and denominator != 0.
	// Treats "stripe dimension > flash dimension" as a hard error elsewhere; the
	// modulo check exists to require even tiling.
	bool divides_evenly(unsigned int numerator, unsigned int denominator)
	{
		return denominator != 0 && (numerator % denominator == 0);
	}
}

void DeviceParameterSet::ValidateAndAbortOnError()
{
	/* Write-staging capacity floor.  A write's underlying flash transactions are
	 * already segmented to at most one flash page each (existing behavior,
	 * untouched here) -- so the combined SRAM+DRAM write-staging capacity only
	 * needs to be at least one page to stage any single transaction. Below that,
	 * no write could ever be staged at all, which is a configuration error, not
	 * a degenerate-but-usable device. */
	if ((uint64_t)Write_Staging_SRAM_Capacity + (uint64_t)Write_Staging_DRAM_Capacity
		< (uint64_t)Flash_Parameters.Page_Capacity)
	{
		std::cout << "ERROR: Write_Staging_SRAM_Capacity (" << Write_Staging_SRAM_Capacity
			<< ") + Write_Staging_DRAM_Capacity (" << Write_Staging_DRAM_Capacity
			<< ") is smaller than one flash page (" << Flash_Parameters.Page_Capacity
			<< " bytes) -- no write could ever be staged. Increase one or both capacities."
			<< std::endl;
		std::cout.flush();
		std::exit(1);
	}

	/* M1.2c.  Checked unconditionally, ahead of the ZNS-only branch below, since
	 * an ONFI misconfiguration is not a ZNS concern and must be caught for every
	 * block-management mode. Flash_Comm_Protocol is now the authoritative public
	 * interface-family selector (NVDDR2 legacy vs NVLPDDR4 ONFI 5.0/6.0); every
	 * rule here is a no-op for a configuration that never names NVLPDDR4 or any
	 * ONFI_* element, which is how "legacy XML behaves exactly as before"
	 * extends to validation as well as to simulation results. */
	if (Flash_Comm_Protocol == SSD_Components::ONFI_Protocol::NVDDR2)
	{
		if (Onfi_Revision != SSD_Components::ONFI_Revision::LEGACY)
		{
			std::cout << "ERROR: Flash_Comm_Protocol=NVDDR2 (the legacy interface identifier) is "
				"contradictory with ONFI_Revision=" << SSD_Components::ONFITiming::RevisionName(Onfi_Revision)
				<< ". Use Flash_Comm_Protocol=NVLPDDR4 for ONFI 5.0/6.0 NV-LPDDR4 timing." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Protocol_Mode_Seen)
		{
			std::cout << "ERROR: ONFI_Protocol_Mode was specified under Flash_Comm_Protocol=NVDDR2. "
				"ONFI_Protocol_Mode is only meaningful once Flash_Comm_Protocol=NVLPDDR4." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Timing_Mode_Seen)
		{
			std::cout << "ERROR: ONFI_Timing_Mode was specified under Flash_Comm_Protocol=NVDDR2. "
				"ONFI_Timing_Mode requires Flash_Comm_Protocol=NVLPDDR4." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Overrides.Any())
		{
			std::cout << "ERROR: an ONFI_Override_* parameter was specified under Flash_Comm_Protocol=NVDDR2. "
				"ONFI overrides require Flash_Comm_Protocol=NVLPDDR4." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Column_Address_Cycles_Seen || Onfi_Row_Address_Cycles_Seen)
		{
			/* M1.4d.  Legacy NVDDR2 uses its own fixed, hardcoded packet-count
			 * convention (ONFIConventionalTimingProfile's own frozen
			 * constructor call, never touched by this feature) and has no
			 * concept of a configurable address-cycle count; these fields
			 * are meaningless there, same treatment as every other ONFI_*
			 * field under NVDDR2. */
			std::cout << "ERROR: ONFI_Column_Address_Cycles/ONFI_Row_Address_Cycles were specified under "
				"Flash_Comm_Protocol=NVDDR2. These fields require Flash_Comm_Protocol=NVLPDDR4; legacy "
				"NVDDR2 timing uses its own fixed packet-count convention and is not affected by them."
				<< std::endl;
			std::cout.flush();
			std::exit(1);
		}
		// Channel_Transfer_Rate is unrestricted here: it drives legacy NV-DDR2
		// timing exactly as it always has, whether stated or left at default.
	}
	else // Flash_Comm_Protocol == NVLPDDR4
	{
		if (Onfi_Revision == SSD_Components::ONFI_Revision::LEGACY)
		{
			std::cout << "ERROR: Flash_Comm_Protocol=NVLPDDR4 requires ONFI_Revision to be ONFI_5_0 or "
				"ONFI_6_0; LEGACY names MQSim's own NV-DDR2 constants and is contradictory with the "
				"NVLPDDR4 interface. There is no default revision, so one is never chosen silently." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Protocol_Mode == SSD_Components::ONFI_Protocol_Mode::SCA
			&& Onfi_Revision != SSD_Components::ONFI_Revision::ONFI_6_0)
		{
			/* M1.3.  SCA does not exist in ONFI 5.0 (a full-text search of the
			 * ONFI 5.0 Gold specification for "SCA" found zero matches,
			 * confirmed during the M1.0 architecture phase); a configuration
			 * naming SCA under ONFI_5_0 is rejected rather than silently
			 * treated as if it meant ONFI 6.0. */
			std::cout << "ERROR: ONFI_Protocol_Mode=SCA requires ONFI_Revision=ONFI_6_0; SCA is not "
				"part of the ONFI 5.0 specification. ONFI_Revision="
				<< SSD_Components::ONFITiming::RevisionName(Onfi_Revision) << " was specified." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (!Onfi_Timing_Mode_Seen)
		{
			std::cout << "ERROR: Flash_Comm_Protocol=NVLPDDR4 with ONFI_Revision="
				<< SSD_Components::ONFITiming::RevisionName(Onfi_Revision)
				<< " requires ONFI_Timing_Mode to be specified explicitly; there is no default, so a timing "
				"mode is never chosen silently." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (!SSD_Components::ONFITiming::ModeIsLegalFor(Onfi_Revision, Onfi_Timing_Mode))
		{
			std::cout << "ERROR: ONFI_Timing_Mode=" << Onfi_Timing_Mode << " is not a timing mode "
				<< SSD_Components::ONFITiming::RevisionName(Onfi_Revision) << " NV-LPDDR4 defines "
				<< "(valid range for this revision is 0.."
				<< SSD_Components::ONFITiming::HighestModeFor(Onfi_Revision) << ")." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		/* ONFI_Timing_Mode is authoritative: its nominal transfer rate is
		 * resolved from the ONFI mode table, and Channel_Transfer_Rate is not
		 * read when building this channel. A Channel_Transfer_Rate the user
		 * actually stated is therefore redundant information, not a second
		 * knob -- rather than silently ignore it (which could hide a config
		 * carried over from a legacy template and never updated) or let it
		 * silently win over the mode, an explicitly-stated rate must exactly
		 * agree with the mode's own resolved rate. */
		if (Channel_Transfer_Rate_Seen)
		{
			SSD_Components::ONFITimingMode resolved_mode;
			SSD_Components::ONFITiming::ModeInfo(Onfi_Timing_Mode, resolved_mode); // legal mode, just validated above
			if (Channel_Transfer_Rate != resolved_mode.Rate_MTps)
			{
				std::cout << "ERROR: Channel_Transfer_Rate=" << Channel_Transfer_Rate
					<< " conflicts with ONFI_Timing_Mode=" << Onfi_Timing_Mode << "'s nominal rate of "
					<< resolved_mode.Rate_MTps << " MT/s. ONFI_Timing_Mode is authoritative for NVLPDDR4; "
					"omit Channel_Transfer_Rate or set it to exactly " << resolved_mode.Rate_MTps
					<< " to state it redundantly." << std::endl;
				std::cout.flush();
				std::exit(1);
			}
		}
		/* M1.3.  The ONFI_Override_* symbols (t_RC, t_ADL, t_CCS, ...) name
		 * Conventional-protocol constants; SCA's own command/address and
		 * DQ-setup constants (tCELCLK, tCACI, tCDL, ...) have no
		 * one-for-one correspondence to them, so silently applying a
		 * Conventional override to an SCA profile would misrepresent which
		 * constant actually changed. M1.3 does not expose SCA-specific
		 * override parameters; any ONFI_Override_* under SCA is rejected
		 * explicitly rather than silently ignored or misapplied. */
		if (Onfi_Protocol_Mode == SSD_Components::ONFI_Protocol_Mode::SCA && Onfi_Overrides.Any())
		{
			std::cout << "ERROR: an ONFI_Override_* parameter was specified under "
				"ONFI_Protocol_Mode=SCA. SCA's timing constants (Table 5-9) are not the same "
				"parameters the Conventional ONFI_Override_* symbols name, and no SCA-specific "
				"override parameters are implemented; remove the override(s) or use CONVENTIONAL."
				<< std::endl;
			std::cout.flush();
			std::exit(1);
		}
		// Reaching here, Onfi_Protocol_Mode is CONVENTIONAL (SCA with any
		// override already exited above).
		for (int i = 0; i < SSD_Components::ONFITimingOverrides::ParamCount; i++)
		{
			if (!Onfi_Overrides.Present[i]) {
				continue;
			}
			if (Onfi_Overrides.Value[i] < 0.0)
			{
				std::cout << "ERROR: invalid parameter override ONFI_Override_"
					<< SSD_Components::ONFITimingOverrides::Name((SSD_Components::ONFITimingParam)i)
					<< "=" << Onfi_Overrides.Value[i] << "; timing parameters must be non-negative." << std::endl;
				std::cout.flush();
				std::exit(1);
			}
		}

		/* M1.4d.  Resolve ONFI_Column_Address_Cycles/ONFI_Row_Address_Cycles
		 * to the specification's own documented reference default (ONFI 6.0
		 * Sec 6.7.1.19: "Throughout this specification examples are shown
		 * with 2-byte column addresses and 3-byte row addresses") when not
		 * explicitly stated, resolved IN PLACE so every later reader
		 * (BuildConventionalProfile, BuildSCAProfile, the provenance writer
		 * below) sees one authoritative, already-resolved value; _Seen
		 * remains the only record of whether this was a reference default
		 * or an explicit override, for provenance disclosure. This is a
		 * reference default, not a universal hardware constant -- the
		 * specification itself states address-cycle counts are vendor/
		 * device-dependent (Parameter Page Byte 101) and explicit
		 * device-specific values are accepted below. */
		if (!Onfi_Column_Address_Cycles_Seen) {
			Onfi_Column_Address_Cycles = 2;
		}
		if (!Onfi_Row_Address_Cycles_Seen) {
			Onfi_Row_Address_Cycles = 3;
		}

		/* Representable range: ONFI 6.0 Sec 6.7.1.19 packs each count into
		 * 4 bits of Parameter Page Byte 101 ("Bits 0-3"/"Bits 4-7") and
		 * requires each to be "greater than zero" -- so 1..15 is the only
		 * representable range for either field, regardless of geometry. */
		if (Onfi_Column_Address_Cycles < 1 || Onfi_Column_Address_Cycles > 15)
		{
			std::cout << "ERROR: ONFI_Column_Address_Cycles=" << Onfi_Column_Address_Cycles
				<< " is not representable: ONFI 6.0 Parameter Page Byte 101 packs this count into "
				"4 bits (Sec 6.7.1.19) and requires it to be greater than zero, so only 1..15 is valid."
				<< std::endl;
			std::cout.flush();
			std::exit(1);
		}
		if (Onfi_Row_Address_Cycles < 1 || Onfi_Row_Address_Cycles > 15)
		{
			std::cout << "ERROR: ONFI_Row_Address_Cycles=" << Onfi_Row_Address_Cycles
				<< " is not representable: ONFI 6.0 Parameter Page Byte 101 packs this count into "
				"4 bits (Sec 6.7.1.19) and requires it to be greater than zero, so only 1..15 is valid."
				<< std::endl;
			std::cout.flush();
			std::exit(1);
		}

		/* Geometry sufficiency: per ONFI 6.0 Sec 4.3 ("The address is
		 * comprised of a row address and a column address. The row address
		 * identifies the page, block, and LUN to be accessed. The column
		 * address identifies the byte or word within a page to access."),
		 * the column address must span the configured page capacity and
		 * the row address must span the configured page/block/plane/LUN
		 * space -- reject a configuration whose stated address-cycle count
		 * (reference default or explicit override alike) cannot actually
		 * reach every page/block/LUN or every byte of the configured page,
		 * rather than silently truncating addresses MQSim would generate.
		 * Plane is folded into the row address space here (not a separate
		 * field in this geometry model; a real device would fold it into
		 * the block address's own low bits the same way). */
		{
			const unsigned long long column_address_space = 1ULL << (8ULL * (unsigned long long)Onfi_Column_Address_Cycles);
			if (column_address_space < (unsigned long long)Flash_Parameters.Page_Capacity)
			{
				std::cout << "ERROR: ONFI_Column_Address_Cycles=" << Onfi_Column_Address_Cycles
					<< " can address at most " << column_address_space << " bytes, which cannot reach "
					"every byte of the configured " << Flash_Parameters.Page_Capacity
					<< "-byte page (Flash_Parameter_Set's Page_Capacity). Increase "
					"ONFI_Column_Address_Cycles or reduce the page capacity." << std::endl;
				std::cout.flush();
				std::exit(1);
			}
			const unsigned long long row_address_space = 1ULL << (8ULL * (unsigned long long)Onfi_Row_Address_Cycles);
			const unsigned long long configured_row_space =
				(unsigned long long)Flash_Parameters.Page_No_Per_Block
				* (unsigned long long)Flash_Parameters.Block_No_Per_Plane
				* (unsigned long long)Flash_Parameters.Plane_No_Per_Die
				* (unsigned long long)Flash_Parameters.Die_No_Per_Chip;
			if (row_address_space < configured_row_space)
			{
				std::cout << "ERROR: ONFI_Row_Address_Cycles=" << Onfi_Row_Address_Cycles
					<< " can address at most " << row_address_space << " page/block/plane/LUN "
					"combinations, which cannot reach every one of the configured " << configured_row_space
					<< " (Die_No_Per_Chip * Plane_No_Per_Die * Block_No_Per_Plane * Page_No_Per_Block). "
					"Increase ONFI_Row_Address_Cycles or reduce the configured geometry." << std::endl;
				std::cout.flush();
				std::exit(1);
			}
		}
	}

	/* M2.2 Checkpoint 1 (docs/pslc/M2.1_IMPLEMENTATION_CONTRACT.md §5.2).  Runs
	 * unconditionally -- before the ZNS-only branch below -- since pSLC
	 * validation applies regardless of BlockManagementMode (including the D6
	 * ZNS-conflict check itself, which must fire however this function would
	 * otherwise have branched). A no-op whenever pSLC_Enabled=false: every
	 * check below is gated on it, so legacy behavior for every existing
	 * configuration is completely unchanged. */
	if (pSLC_Enabled)
	{
		std::vector<std::string> pslc_errors;

		if (!pSLC_Reservation_Percent_Seen)
		{
			pslc_errors.push_back("pSLC_Enabled=true requires pSLC_Reservation_Percent to be explicitly specified.");
		}
		else if (pSLC_Reservation_Percent < 1 || pSLC_Reservation_Percent > 99)
		{
			std::ostringstream oss;
			oss << "pSLC_Reservation_Percent=" << pSLC_Reservation_Percent << " is invalid; must be in [1, 99]. "
				"0 means no reservation (use pSLC_Enabled=false instead); 100 leaves no native pool.";
			pslc_errors.push_back(oss.str());
		}
		if (!pSLC_Read_Latency_ns_Seen)
		{
			pslc_errors.push_back("pSLC_Enabled=true requires pSLC_Read_Latency_ns to be explicitly specified; "
				"pSLC timing is not derived from native NAND parameters.");
		}
		else if (pSLC_Read_Latency_ns <= 0)
		{
			pslc_errors.push_back("pSLC_Read_Latency_ns must be a positive duration.");
		}
		if (!pSLC_Program_Latency_ns_Seen)
		{
			pslc_errors.push_back("pSLC_Enabled=true requires pSLC_Program_Latency_ns to be explicitly specified; "
				"pSLC timing is not derived from native NAND parameters.");
		}
		else if (pSLC_Program_Latency_ns <= 0)
		{
			pslc_errors.push_back("pSLC_Program_Latency_ns must be a positive duration.");
		}
		if (!pSLC_Erase_Latency_ns_Seen)
		{
			pslc_errors.push_back("pSLC_Enabled=true requires pSLC_Erase_Latency_ns to be explicitly specified; "
				"pSLC timing is not derived from native NAND parameters.");
		}
		else if (pSLC_Erase_Latency_ns <= 0)
		{
			pslc_errors.push_back("pSLC_Erase_Latency_ns must be a positive duration.");
		}
		if (!pSLC_Max_Erase_Count_Seen)
		{
			pslc_errors.push_back("pSLC_Enabled=true requires pSLC_Max_Erase_Count to be explicitly specified; "
				"pSLC endurance is not derived from the native Block_PE_Cycles_Limit.");
		}
		else if (pSLC_Max_Erase_Count == 0)
		{
			pslc_errors.push_back("pSLC_Max_Erase_Count must be greater than 0.");
		}
		if (pSLC_Fold_Low_Watermark_Percent >= pSLC_Fold_High_Watermark_Percent)
		{
			std::ostringstream oss;
			oss << "pSLC_Fold_Low_Watermark_Percent=" << pSLC_Fold_Low_Watermark_Percent
				<< " must be strictly less than pSLC_Fold_High_Watermark_Percent="
				<< pSLC_Fold_High_Watermark_Percent << ".";
			pslc_errors.push_back(oss.str());
		}
		if (pSLC_Fold_High_Watermark_Percent < 1 || pSLC_Fold_High_Watermark_Percent > 100)
		{
			std::ostringstream oss;
			oss << "pSLC_Fold_High_Watermark_Percent=" << pSLC_Fold_High_Watermark_Percent << " is invalid; must be in [1, 100].";
			pslc_errors.push_back(oss.str());
		}
		/* M5 Phase 3B.  pSLC_Idle_Fold_Enabled=true selects an optional,
		 * idle-time background-folding trigger this release does not
		 * implement (see GCAndWLUnitBase::CheckFoldbackRequired's own
		 * comment). This is NOT a configuration error -- the field's
		 * default is also true, mandatory pressure-driven fold-back (the
		 * occupancy-crossing-the-high-watermark trigger) is completely
		 * unaffected by this flag's value either way, and rejecting a
		 * long-standing, round-tripping default would break every existing
		 * pSLC configuration that never mentions this element. Disclosed
		 * only when the XML explicitly asked for it, so an unrelated
		 * config is not warned about a feature it never requested. */
		if (pSLC_Idle_Fold_Enabled_Seen && pSLC_Idle_Fold_Enabled)
		{
			PRINT_MESSAGE("pSLC_Idle_Fold_Enabled=true was explicitly requested, but this release does "
				"not implement idle-time background fold-back -- only pressure-driven fold-back "
				"(occupancy reaching pSLC_Fold_High_Watermark_Percent) runs. Mandatory forward "
				"progress is unaffected: pressure-driven fold-back does not read this flag.")
		}
		// D6: pSLC and ZNS are mutually exclusive, rejected explicitly. One-shot
		// programming is independent of this restriction and is unaffected by
		// either choice -- stated here because this is the one place that
		// combination is actually rejected; no code path disables or alters
		// one-shot eligibility because of it.
		if (Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::ZNS)
		{
			pslc_errors.push_back("pSLC_Enabled=true and BlockManagementMode=ZNS are mutually exclusive in this "
				"release; pick exactly one. One-shot programming is independent of this restriction and is "
				"unaffected by either choice.");
		}

		// M2.7 Checkpoint A.  pSLC host-write routing for FDP is approved only
		// under NVMeFDPMode=PERSISTENTLY_ISOLATED (docs/pslc/M2.7_FDP_PSLC_ARCHITECTURE.md
		// D3/Sec 6): PERSISTENTLY_ISOLATED's GC relocation already preserves a
		// victim's own RUH, which is what pSLC fold-back's placement-preserving
		// guarantee (D4) depends on, whereas INITIALLY_ISOLATED's GC relocation
		// co-locates different RUHs' data into one shared destination
		// (FlashBlockManagerFDP::AllocateBlockPageForGcWrite's INITIALLY_ISOLATED
		// branch) -- structurally incompatible with pSLC's exclusive-ownership
		// invariant (D2), not merely an unimplemented case. This is therefore a
		// MODE-CONDITIONAL rejection, unlike the ZNS check above, which stays an
		// unconditional, permanent exclusion (D6) untouched by this change.
		//
		// NOTE: accepting PERSISTENTLY_ISOLATED here does not yet mean FDP+pSLC
		// runs correctly -- the per-RUH pSLC allocator is not implemented until
		// Checkpoints B/C of the same architecture document. StorageSubsystemBuilder.cpp
		// refuses explicitly, before any workload executes, if this combination
		// reaches device construction ahead of that allocator -- see the guard
		// there -- so this acceptance can never silently fall back to running as
		// unmodified native FDP while claiming pSLC is active.
		if (Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::FDP || NVMeFDPEnabled)
		{
			if (NVMeFDPMode == SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED)
			{
				pslc_errors.push_back("pSLC_Enabled=true with FDP (BlockManagementMode=FDP or NVMeFDPEnabled=true) "
					"requires NVMeFDPMode=PERSISTENTLY_ISOLATED. The current NVMeFDPMode=INITIALLY_ISOLATED is not "
					"supported with pSLC, because INITIALLY_ISOLATED allows garbage collection to co-locate data "
					"from different Reclaim Unit Handles, which would silently break pSLC fold-back's "
					"placement-preserving guarantee. Set NVMeFDPMode=PERSISTENTLY_ISOLATED, or disable pSLC.");
			}
			// NVMeFDPMode=PERSISTENTLY_ISOLATED: no error pushed here. Approved
			// combination (D3) -- see the StorageSubsystemBuilder.cpp guard note
			// above for why this cannot yet execute as a working pSLC path.
		}

		// Geometry/technology consistency and the capacity-feasibility check
		// itself are only meaningful once the mandatory fields above are all
		// present and the percentage is in range -- an incomplete or malformed
		// configuration should report ITS OWN errors, not a derived, confusing
		// secondary one computed from values that were never validated.
		if (pslc_errors.empty())
		{
			const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Parameters.Flash_Technology);
			if (Flash_Parameters.Page_No_Per_Block % bits != 0)
			{
				std::ostringstream oss;
				oss << "Page_No_Per_Block=" << Flash_Parameters.Page_No_Per_Block << " is not evenly divisible by "
					<< bits << " bits/cell (Flash_Technology=" << (int)Flash_Parameters.Flash_Technology
					<< "), which pSLC's effective-capacity formula requires.";
				pslc_errors.push_back(oss.str());
			}
			else
			{
				const unsigned int plane_count = Flash_Channel_Count * Chip_No_Per_Channel
					* Flash_Parameters.Die_No_Per_Chip * Flash_Parameters.Plane_No_Per_Die;
				const SSD_Components::PslcCapacity::EffectiveCapacity cap = SSD_Components::PslcCapacity::ComputeEffectiveCapacity(
					Flash_Parameters.Block_No_Per_Plane, Flash_Parameters.Page_No_Per_Block, plane_count,
					pSLC_Reservation_Percent, Flash_Parameters.Flash_Technology, Overprovisioning_Ratio);
				if (cap.reservedBlocksPerPlane < 1)
				{
					std::ostringstream oss;
					oss << "pSLC_Reservation_Percent=" << pSLC_Reservation_Percent << " rounds to 0 reserved blocks "
						"on this geometry (Block_No_Per_Plane=" << Flash_Parameters.Block_No_Per_Plane
						<< "); increase pSLC_Reservation_Percent or Block_No_Per_Plane. "
						"Silently reserving 0 blocks is not allowed.";
					pslc_errors.push_back(oss.str());
				}
				else
				{
					// max_ongoing_gc_reqs_per_plane: the literal `10` passed at
					// GCAndWLUnitPageLevel's own construction call site
					// (StorageSubsystemBuilder.cpp), reused here (not
					// re-derived) so this check can never silently diverge from
					// the real, already-approved GC admission cap.
					const SSD_Components::PslcCapacity::FeasibilityResult feas = SSD_Components::PslcCapacity::CheckFeasibility(
						cap.nativeBlocksPerPlane, Flash_Parameters.Page_No_Per_Block, cap.hostVisibleLogicalPages,
						plane_count, GC_Exec_Threshold, 10u, pSLC_Foldback_Reserve_Blocks_Per_Plane);
					if (!feas.feasible)
					{
						std::ostringstream oss;
						oss << "pSLC configuration is infeasible on this geometry: the native pool has "
							<< cap.nativeBlocksPerPlane << " blocks per plane, of which " << feas.requiredNativeHeadroomBlocks
							<< " are reserved for GC/fold-back headroom (GC threshold " << feas.gcThresholdBlocks
							<< " + 1 write frontier + " << pSLC_Foldback_Reserve_Blocks_Per_Plane << " fold-back reserve), "
							"leaving " << feas.availableNativeDataBlocksPerPlane << " for data -- but the device's full "
							"host-visible capacity requires at least " << feas.hostVisibleBlocksPerPlane << " native "
							"blocks per plane, since pSLC never holds a permanent copy of anything. "
							"Reduce pSLC_Reservation_Percent, increase Overprovisioning_Ratio, or reduce "
							"pSLC_Foldback_Reserve_Blocks_Per_Plane; silently accepting an infeasible configuration "
							"is not allowed.";
						pslc_errors.push_back(oss.str());
					}
					else
					{
						/* M2.3 Checkpoint 2, Step 7.  A validation-time breadcrumb --
						 * mirroring the existing "Block management mode: ZNS
						 * (validation passed)." precedent below -- reporting the
						 * RESOLVED capacity/provenance values directly from
						 * validation, which runs (and this breadcrumb prints)
						 * regardless of whether the temporary runtime-execution
						 * gate in main.cpp later refuses to run a workload.
						 * Deliberately NOT gated on, or routed through, that gate:
						 * this is configuration-time reporting, not execution, so
						 * a deterministic validation-only test can confirm pSLC's
						 * resolved provenance values without needing a completed
						 * run's result document -- and without weakening the gate,
						 * which fires later and is untouched by this. */
						std::cout << "pSLC configuration valid: Resolved_Blocks_Per_Plane="
							<< cap.reservedBlocksPerPlane << " Native_Blocks_Per_Plane=" << cap.nativeBlocksPerPlane
							<< " Host_Visible_Capacity_Pages=" << cap.hostVisibleLogicalPages
							<< " GC_Threshold_Blocks=" << feas.gcThresholdBlocks << std::endl;
					}
				}
			}
		}

		if (!pslc_errors.empty())
		{
			std::cout << "ERROR: pSLC configuration is invalid:" << std::endl;
			for (const auto& msg : pslc_errors)
			{
				std::cout << "  - " << msg << std::endl;
			}
			std::cout.flush();
			std::exit(1);
		}
	}

	// Validation is only meaningful for ZNS mode; the legacy modes already had implicit
	// validation (or none at all) in the existing builder, and we don't want to break
	// existing FDP/MultiStream configs by tightening their rules here.
	if (Block_Management_Mode != SSD_Components::BlockAllocationSchemeType::ZNS)
	{
		// One historical sanity rail: if the user passes BlockManagementMode=FDP we
		// require NVMeFDPEnabled=true (and vice versa) so the two switches don't
		// disagree silently. MULTI_STREAM is the safe default; we don't touch it.
		if (Block_Management_Mode == SSD_Components::BlockAllocationSchemeType::FDP && !NVMeFDPEnabled)
		{
			std::cout << "ERROR: BlockManagementMode=FDP requires NVMeFDPEnabled=true; the two are mutually exclusive with MULTI_STREAM/ZNS." << std::endl;
			std::cout.flush();
			std::exit(1);
		}
		return;
	}

	std::vector<std::string> errors;

	// Rule 1: ZNS and FDP are mutually exclusive at the block management layer.
	// Both rewrite block allocation in incompatible ways; allowing both would
	// silently make one of them dead code.
	if (NVMeFDPEnabled)
	{
		errors.push_back("BlockManagementMode=ZNS and NVMeFDPEnabled=true are mutually exclusive; pick exactly one.");
	}

	// Rule 2: each stripe dimension must be in [1, flash dimension] and must evenly
	// tile the flash dimension so the device contains an integer number of zones.
	if (ZNS_Stripe_Channels == 0 || ZNS_Stripe_Channels > Flash_Channel_Count
		|| !divides_evenly(Flash_Channel_Count, ZNS_Stripe_Channels))
	{
		std::ostringstream oss;
		oss << "Invalid ZNS_Stripe_Channels=" << ZNS_Stripe_Channels
			<< "; must be in [1, " << Flash_Channel_Count << "] and divide Flash_Channel_Count="
			<< Flash_Channel_Count << " evenly.";
		errors.push_back(oss.str());
	}
	if (ZNS_Stripe_Chips == 0 || ZNS_Stripe_Chips > Chip_No_Per_Channel
		|| !divides_evenly(Chip_No_Per_Channel, ZNS_Stripe_Chips))
	{
		std::ostringstream oss;
		oss << "Invalid ZNS_Stripe_Chips=" << ZNS_Stripe_Chips
			<< "; must be in [1, " << Chip_No_Per_Channel << "] and divide Chip_No_Per_Channel="
			<< Chip_No_Per_Channel << " evenly.";
		errors.push_back(oss.str());
	}
	if (ZNS_Stripe_Dies == 0 || ZNS_Stripe_Dies > Flash_Parameters.Die_No_Per_Chip
		|| !divides_evenly(Flash_Parameters.Die_No_Per_Chip, ZNS_Stripe_Dies))
	{
		std::ostringstream oss;
		oss << "Invalid ZNS_Stripe_Dies=" << ZNS_Stripe_Dies
			<< "; must be in [1, " << Flash_Parameters.Die_No_Per_Chip
			<< "] and divide Die_No_Per_Chip evenly.";
		errors.push_back(oss.str());
	}
	if (ZNS_Stripe_Planes == 0 || ZNS_Stripe_Planes > Flash_Parameters.Plane_No_Per_Die
		|| !divides_evenly(Flash_Parameters.Plane_No_Per_Die, ZNS_Stripe_Planes))
	{
		std::ostringstream oss;
		oss << "Invalid ZNS_Stripe_Planes=" << ZNS_Stripe_Planes
			<< "; must be in [1, " << Flash_Parameters.Plane_No_Per_Die
			<< "] and divide Plane_No_Per_Die evenly.";
		errors.push_back(oss.str());
	}
	if (ZNS_Blocks_Per_Zone == 0 || ZNS_Blocks_Per_Zone > Flash_Parameters.Block_No_Per_Plane
		|| !divides_evenly(Flash_Parameters.Block_No_Per_Plane, ZNS_Blocks_Per_Zone))
	{
		std::ostringstream oss;
		oss << "Invalid ZNS_Blocks_Per_Zone=" << ZNS_Blocks_Per_Zone
			<< "; must be in [1, " << Flash_Parameters.Block_No_Per_Plane
			<< "] and divide Block_No_Per_Plane evenly.";
		errors.push_back(oss.str());
	}

	// Rule 3: derive Total_Zones; check resource caps once we know it.
	// (Only attempt this computation if no geometry error fired above; otherwise the
	// numbers below would be garbage and just add noise to the report.)
	if (errors.empty())
	{
		unsigned int total_zones =
			(Flash_Channel_Count / ZNS_Stripe_Channels) *
			(Chip_No_Per_Channel / ZNS_Stripe_Chips) *
			(Flash_Parameters.Die_No_Per_Chip / ZNS_Stripe_Dies) *
			(Flash_Parameters.Plane_No_Per_Die / ZNS_Stripe_Planes) *
			(Flash_Parameters.Block_No_Per_Plane / ZNS_Blocks_Per_Zone);

		if (total_zones == 0)
		{
			errors.push_back("ZNS geometry produces zero zones; check stripe and blocks-per-zone vs flash geometry.");
		}
		if (ZNS_Max_Open_Resources == 0)
		{
			errors.push_back("ZNS_Max_Open_Resources must be >= 1.");
		}
		if (ZNS_Max_Active_Resources == 0)
		{
			errors.push_back("ZNS_Max_Active_Resources must be >= 1.");
		}
		if (ZNS_Max_Open_Resources > ZNS_Max_Active_Resources)
		{
			std::ostringstream oss;
			oss << "ZNS_Max_Open_Resources=" << ZNS_Max_Open_Resources
				<< " must be <= ZNS_Max_Active_Resources=" << ZNS_Max_Active_Resources
				<< " (NVMe ZNS spec).";
			errors.push_back(oss.str());
		}
		if (ZNS_Max_Active_Resources > total_zones && total_zones != 0)
		{
			std::ostringstream oss;
			oss << "ZNS_Max_Active_Resources=" << ZNS_Max_Active_Resources
				<< " exceeds Total_Zones=" << total_zones << ".";
			errors.push_back(oss.str());
		}
	}

	if (!errors.empty())
	{
		// Write every error to stdout (the test harness only scans stdout) so a single
		// invalid run lists all problems at once -- much friendlier than fail-fast.
		std::cout << "ERROR: ZNS configuration is invalid:" << std::endl;
		for (const auto& msg : errors)
		{
			std::cout << "  - " << msg << std::endl;
		}
		std::cout.flush();
		std::exit(1);
	}

	// Happy path: emit an audible breadcrumb so tests can assert that ZNS mode
	// actually engaged ("ZNS" appears in stdout).
	std::cout << "Block management mode: ZNS (validation passed)." << std::endl;
	std::cout.flush();
}
