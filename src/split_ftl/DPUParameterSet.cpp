#include "DPUParameterSet.h"
#include <set>
#include <string>
#include "../utils/XmlDuplicateCheck.h"
#include <string>
#include "../communication/DelayParameter.h"
#include <cstring>
#include <stdexcept>
#include "../sim/Sim_Defs.h"

double DPUParameterSet::RDMA_Bandwidth = 4.0;
unsigned int DPUParameterSet::RDMA_Latency = 1000;
unsigned int DPUParameterSet::RDMA_MTU = 4096;
unsigned int DPUParameterSet::RDMA_Packet_Overhead = 0;
unsigned int DPUParameterSet::RDMA_NIC_Processing_Delay = 0;
unsigned int DPUParameterSet::NVMeOF_Target_Processing_Delay = 0;
unsigned int DPUParameterSet::NVMeOF_Target_Write_Processing_Delay = 0;
unsigned int DPUParameterSet::NVMeOF_Write_Completion_Coalescing_Delay = 0;
unsigned int DPUParameterSet::NVMeOF_Write_Completion_Coalescing_Threshold = 0;
unsigned int DPUParameterSet::NVMeOF_Write_Completion_Coalescing_Min_InFlight = 2;

std::string DPUParameterSet::Data_Cache_Mode = "WRITE_THROUGH";
unsigned int DPUParameterSet::Backend_Queue_Depth = 64;
uint16_t DPUParameterSet::Queue_Fetch_Size = 2048;//host-facing SQ consumer window of the DPU itself
unsigned int DPUParameterSet::JBOF_Logical_Page_Size = 0;// 0 means "take the backend's page size"
unsigned int DPUParameterSet::Stripe_Unit_Sectors = 0;// 0 means "one logical page", the per-page stripe
unsigned int DPUParameterSet::Data_Cache_Capacity = 1073741824;
unsigned int DPUParameterSet::Data_Cache_DRAM_Row_Size = 8192;
unsigned int DPUParameterSet::Data_Cache_DRAM_Data_Rate = 2133;
unsigned int DPUParameterSet::Data_Cache_DRAM_Data_Busrt_Size = 8;
unsigned int DPUParameterSet::Data_Cache_DRAM_tRCD = 14;
unsigned int DPUParameterSet::Data_Cache_DRAM_tCL = 14;
unsigned int DPUParameterSet::Data_Cache_DRAM_tRP = 14;

unsigned int DPUParameterSet::DPU_Core_Count = 0;// 0 disables the M3 compute-contention model
sim_time_type DPUParameterSet::DPU_Processing_Time_Per_Fragment_ns = 0;

BackendPCIeTopology DPUParameterSet::Backend_PCIe_Topology = BackendPCIeTopology::STAR;
double DPUParameterSet::Backend_PCIe_Lane_Bandwidth = 4.0;
sim_time_type DPUParameterSet::Backend_PCIe_Propagation_Delay = Communication_Components::PCIE_PROPAGATION_DELAY_DEFAULT_NS;
sim_time_type DPUParameterSet::Backend_CQE_Processing_Delay = 1000;//DPU completion-entry processing time, nanoseconds
unsigned int DPUParameterSet::Backend_PCIe_Lane_Count = 4;

namespace
{
	/* Digits only, so "-1", "1.5" or an empty value is refused, not wrapped or
	 * truncated.  The whole-page check is the builder's. */
	unsigned int ParseStripeUnitSectors(const std::string& text)
	{
		const auto first = text.find_first_not_of(" \t\r\n");
		const auto last = text.find_last_not_of(" \t\r\n");
		const std::string value = (first == std::string::npos)
			? std::string()
			: text.substr(first, last - first + 1);
		if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
			PRINT_ERROR("Stripe_Unit_Sectors is \"" << value << "\", which is not a whole number of "
				<< "512-byte sectors. Use 0 for the default one-page stripe, or a positive multiple "
				<< "of the logical page size in sectors.")
		}
		unsigned long long parsed = 0;
		try {
			parsed = std::stoull(value);
		} catch (const std::out_of_range&) {
			parsed = ~0ULL;
		}
		if (parsed > 0xFFFFFFFFULL) {
			PRINT_ERROR("Stripe_Unit_Sectors is " << value << ", which does not fit in 32 bits. A "
				<< "stripe unit is at most one backend SSD's capacity, and the builder rejects a "
				<< "unit larger than that anyway.")
		}
		return (unsigned int)parsed;
	}
}

void DPUParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp = "DPU_Parameter_Set";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "RDMA_Bandwidth";
	std::string val = std::to_string(RDMA_Bandwidth);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "RDMA_Latency";
	val = std::to_string(RDMA_Latency);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "RDMA_MTU";
	val = std::to_string(RDMA_MTU);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "RDMA_Packet_Overhead";
	val = std::to_string(RDMA_Packet_Overhead);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "RDMA_NIC_Processing_Delay";
	val = std::to_string(RDMA_NIC_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeOF_Target_Processing_Delay";
	val = std::to_string(NVMeOF_Target_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeOF_Target_Write_Processing_Delay";
	val = std::to_string(NVMeOF_Target_Write_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeOF_Write_Completion_Coalescing_Delay";
	val = std::to_string(NVMeOF_Write_Completion_Coalescing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeOF_Write_Completion_Coalescing_Threshold";
	val = std::to_string(NVMeOF_Write_Completion_Coalescing_Threshold);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "NVMeOF_Write_Completion_Coalescing_Min_InFlight";
	val = std::to_string(NVMeOF_Write_Completion_Coalescing_Min_InFlight);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Data_Cache_Mode";
	val = Data_Cache_Mode;
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_Queue_Depth";
	val = std::to_string(Backend_Queue_Depth);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Queue_Fetch_Size";
	val = std::to_string(Queue_Fetch_Size);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "JBOF_Logical_Page_Size";
	val = std::to_string(JBOF_Logical_Page_Size);
	xmlwriter.WriteAttributeString(attr, val);

	/* Only when set, like DeviceParameterSet's pSLC fields, so the configuration
	 * digest of a setup that does not use it is unchanged. */
	if (Stripe_Unit_Sectors != 0) {
		attr = "Stripe_Unit_Sectors";
		val = std::to_string(Stripe_Unit_Sectors);
		xmlwriter.WriteAttributeString(attr, val);
	}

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

	attr = "DPU_Core_Count";
	val = std::to_string(DPU_Core_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "DPU_Processing_Time_Per_Fragment_ns";
	val = std::to_string(DPU_Processing_Time_Per_Fragment_ns);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_PCIe_Topology";
	val = (Backend_PCIe_Topology == BackendPCIeTopology::STAR) ? "STAR" : "DEDICATED";
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_PCIe_Lane_Bandwidth";
	val = std::to_string(Backend_PCIe_Lane_Bandwidth);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_PCIe_Lane_Count";
	val = std::to_string(Backend_PCIe_Lane_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_PCIe_Propagation_Delay";
	val = std::to_string(Backend_PCIe_Propagation_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Backend_CQE_Processing_Delay";
	val = std::to_string(Backend_CQE_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	xmlwriter.WriteCloseTag();
}

void DPUParameterSet::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	/* The scalars DPUParameterSet reads. */
	static const std::set<std::string> kDpuScalars = {
		"Backend_CQE_Processing_Delay", "Backend_PCIe_Lane_Bandwidth", "Backend_PCIe_Lane_Count",
		"Backend_PCIe_Propagation_Delay", "Backend_PCIe_Topology", "Backend_Queue_Depth",
		"DPU_Core_Count", "DPU_Processing_Time_Per_Fragment_ns",
		"Data_Cache_Capacity", "Data_Cache_DRAM_Data_Busrt_Size", "Data_Cache_DRAM_Data_Rate",
		"Data_Cache_DRAM_Row_Size", "Data_Cache_DRAM_tCL", "Data_Cache_DRAM_tRCD",
		"Data_Cache_DRAM_tRP", "Data_Cache_Mode", "JBOF_Logical_Page_Size",
		"NVMeOF_Target_Processing_Delay", "NVMeOF_Target_Write_Processing_Delay",
		"NVMeOF_Write_Completion_Coalescing_Delay",
		"NVMeOF_Write_Completion_Coalescing_Min_InFlight",
		"NVMeOF_Write_Completion_Coalescing_Threshold", "Queue_Fetch_Size", "RDMA_Bandwidth",
		"RDMA_Latency", "RDMA_MTU", "RDMA_NIC_Processing_Delay", "RDMA_Packet_Overhead",
		"Stripe_Unit_Sectors"
	};
	Utils::WarnOnDuplicateXmlElements(node, "DPU_Parameter_Set", kDpuScalars);
	bool write_processing_delay_overridden = false;
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "RDMA_Bandwidth") == 0) {
				std::string val = param->value();
				RDMA_Bandwidth = std::stod(val);
			}
			else if (strcmp(param->name(), "RDMA_Latency") == 0) {
				std::string val = param->value();
				RDMA_Latency = std::stoul(val);
			}
			else if (strcmp(param->name(), "RDMA_MTU") == 0) {
				RDMA_MTU = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "RDMA_Packet_Overhead") == 0) {
				RDMA_Packet_Overhead = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "RDMA_NIC_Processing_Delay") == 0) {
				RDMA_NIC_Processing_Delay = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "NVMeOF_Target_Processing_Delay") == 0) {
				NVMeOF_Target_Processing_Delay = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "NVMeOF_Target_Write_Processing_Delay") == 0) {
				NVMeOF_Target_Write_Processing_Delay = std::stoul(param->value());
				write_processing_delay_overridden = true;
			}
			else if (strcmp(param->name(), "NVMeOF_Write_Completion_Coalescing_Delay") == 0) {
				NVMeOF_Write_Completion_Coalescing_Delay = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "NVMeOF_Write_Completion_Coalescing_Threshold") == 0) {
				NVMeOF_Write_Completion_Coalescing_Threshold = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "NVMeOF_Write_Completion_Coalescing_Min_InFlight") == 0) {
				NVMeOF_Write_Completion_Coalescing_Min_InFlight = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "Data_Cache_Mode") == 0) {
				Data_Cache_Mode = param->value();
			}
			else if (strcmp(param->name(), "Backend_Queue_Depth") == 0) {
				std::string val = param->value();
				Backend_Queue_Depth = std::stoul(val);
			}
			else if (strcmp(param->name(), "Queue_Fetch_Size") == 0) {
				std::string val = param->value();
				Queue_Fetch_Size = (uint16_t)std::stoull(val);
			}
			else if (strcmp(param->name(), "JBOF_Logical_Page_Size") == 0) {
				std::string val = param->value();
				JBOF_Logical_Page_Size = std::stoul(val);
			}
			else if (strcmp(param->name(), "Stripe_Unit_Sectors") == 0) {
				Stripe_Unit_Sectors = ParseStripeUnitSectors(param->value());
			}
			else if (strcmp(param->name(), "Data_Cache_Capacity") == 0) {
				std::string val = param->value();
				Data_Cache_Capacity = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_Row_Size") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Row_Size = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_Data_Rate") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Data_Rate = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_Data_Busrt_Size") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_Data_Busrt_Size = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_tRCD") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_tRCD = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_tCL") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_tCL = std::stoul(val);
			}
			else if (strcmp(param->name(), "Data_Cache_DRAM_tRP") == 0) {
				std::string val = param->value();
				Data_Cache_DRAM_tRP = std::stoul(val);
			}
			else if (strcmp(param->name(), "Backend_PCIe_Topology") == 0) {
				std::string val = param->value();
				if (val == "STAR") {
					Backend_PCIe_Topology = BackendPCIeTopology::STAR;
				}
				else if (val == "DEDICATED") {
					Backend_PCIe_Topology = BackendPCIeTopology::DEDICATED;
				}
			}
			else if (strcmp(param->name(), "Backend_PCIe_Lane_Bandwidth") == 0) {
				std::string val = param->value();
				Backend_PCIe_Lane_Bandwidth = std::stod(val);
			}
			else if (strcmp(param->name(), "Backend_PCIe_Lane_Count") == 0) {
				std::string val = param->value();
				Backend_PCIe_Lane_Count = std::stoul(val);
			}
			else if (strcmp(param->name(), "Backend_PCIe_Propagation_Delay") == 0) {
				Backend_PCIe_Propagation_Delay = Communication_Components::ParseBoundedDelayNs(
					param->value(), "Backend_PCIe_Propagation_Delay");
			}
			else if (strcmp(param->name(), "DPU_Core_Count") == 0) {
				DPU_Core_Count = std::stoul(param->value());
			}
			else if (strcmp(param->name(), "DPU_Processing_Time_Per_Fragment_ns") == 0) {
				DPU_Processing_Time_Per_Fragment_ns = Communication_Components::ParseBoundedDelayNs(
					param->value(), "DPU_Processing_Time_Per_Fragment_ns");
			}
			else if (strcmp(param->name(), "Backend_CQE_Processing_Delay") == 0) {
				/* Same validation contract as the transport delays: nanoseconds,
				 * digits only so a negative or fractional value is rejected rather
				 * than wrapped, and the same one-second ceiling that keeps
				 * Simulator->Time() + delay far from overflowing. */
				Backend_CQE_Processing_Delay = Communication_Components::ParseBoundedDelayNs(
					param->value(), "Backend_CQE_Processing_Delay");
			}
		}
		if (!write_processing_delay_overridden) {
			// Backward compatibility: legacy configurations use one target delay
			// for both reads and writes.
			NVMeOF_Target_Write_Processing_Delay = NVMeOF_Target_Processing_Delay;
		}
	}
	catch (...) {
		PRINT_ERROR("Error in the DPU_Parameter_Set!")
	}
}
