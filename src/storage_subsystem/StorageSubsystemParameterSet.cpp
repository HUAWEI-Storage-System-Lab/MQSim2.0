#include "StorageSubsystemParameterSet.h"
#include <set>
#include <string>
#include "../utils/XmlDuplicateCheck.h"

unsigned int StorageSubsystemParameterSet::SSD_Device_Count = 1;
DeviceParameterSet StorageSubsystemParameterSet::SSD_Device_Configuration;
DPUParameterSet StorageSubsystemParameterSet::DPU_Configuration;
StorageSubsystemType StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;


void StorageSubsystemParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "Storage_Subsystem_Parameter_Set";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "SSD_Device_Count";
	std::string val = std::to_string(SSD_Device_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "StorageType";
	val = (StorageType == StorageSubsystemType::SingleSSD) ? "SingleSSD" :
		  (StorageType == StorageSubsystemType::JBOF) ? "JBOF" : "SplitFTLSimple";
	xmlwriter.WriteAttributeString(attr, val);

	SSD_Device_Configuration.SerializeToXml(xmlwriter);
	DPU_Configuration.SerializeToXml(xmlwriter);

	xmlwriter.WriteCloseTag();
}

void StorageSubsystemParameterSet::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	try {
		/* Scalars only: Device_Parameter_Set and DPU_Parameter_Set are structural. */
		static const std::set<std::string> kSubsystemScalars = {
			"SSD_Device_Count", "StorageType"
		};
		Utils::WarnOnDuplicateXmlElements(node, "Storage_Subsystem_Parameter_Set", kSubsystemScalars);
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "SSD_Device_Count") == 0) {
				std::string val = param->value();
				SSD_Device_Count = std::stoul(val);
			}
			else if (strcmp(param->name(), "StorageType") == 0) {
				std::string val = param->value();
				if (val == "SingleSSD") {
					StorageType = StorageSubsystemType::SingleSSD;
				}
				else if (val == "JBOF") {
					StorageType = StorageSubsystemType::JBOF;
				}
				else if (val == "SplitFTLSimple" || val == "SimpleSplitFTL") {
					StorageType = StorageSubsystemType::SimpleSplitFTL;
				}
			}
			else if (strcmp(param->name(), "Device_Parameter_Set") == 0) {
				SSD_Device_Configuration.DeserializeFromXml(param);
			}
			else if (strcmp(param->name(), "DPU_Parameter_Set") == 0) {
				DPU_Configuration.DeserializeFromXml(param);
			}
		}
	}
	catch (...) {
		PRINT_ERROR("Error in the Storage_Subsystem_Parameter_Set!")
	}
}
