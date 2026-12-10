#include "ExecutionParameterSet.h"
#include <set>
#include <string>
#include "utils/XmlDuplicateCheck.h"


HostParameterSet ExecutionParameterSet::Host_Configuration;
StorageSubsystemParameterSet ExecutionParameterSet::Storage_Subsystem_Configuration;


void ExecutionParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "Execution_Parameter_Set";
	xmlwriter.WriteOpenTag(tmp);

	Host_Configuration.SerializeToXml(xmlwriter);
	Storage_Subsystem_Configuration.SerializeToXml(xmlwriter);

	xmlwriter.WriteCloseTag();
}

void ExecutionParameterSet::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	try {
		/* Execution_Parameter_Set holds only the two structural blocks, so it has no
		 * scalar of its own to duplicate. The empty set says that deliberately. */
		static const std::set<std::string> kExecutionScalars = {};
		Utils::WarnOnDuplicateXmlElements(node, "Execution_Parameter_Set", kExecutionScalars);
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Host_Parameter_Set") == 0) {
				Host_Configuration.DeserializeFromXml(param);
			} else if (strcmp(param->name(), "Storage_Subsystem_Parameter_Set") == 0) {
				Storage_Subsystem_Configuration.DeserializeFromXml(param);
			}
		}
	} catch (...) {
		PRINT_ERROR("Error in the Execution_Parameter_Set!")
	}
}
