#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include "../utils/XmlDuplicateCheck.h"
#include <cstring>
#include "HostParameterSet.h"

namespace {
/* Only "true"/"false" (case-insensitive) are accepted; anything else is a
 * configuration error rather than silently falling through to true, which is
 * what a bare "anything but FALSE" comparison would otherwise do for typos
 * like "ture" or stray values like "1"/"yes". */
bool ParseStrictBoolean(const std::string& raw, const char* attributeName) {
	std::string val = raw;
	std::transform(val.begin(), val.end(), val.begin(), ::toupper);
	if (val == "TRUE") return true;
	if (val == "FALSE") return false;
	PRINT_ERROR(attributeName << " must be exactly 'true' or 'false' (case-insensitive); got '" << raw << "'")
	return false; // unreachable: PRINT_ERROR exits
}
}  // namespace


double HostParameterSet::PCIe_Lane_Bandwidth = 4;//uint is GB/s, default is PCIe 5
unsigned int HostParameterSet::PCIe_Lane_Count = 4;
sim_time_type HostParameterSet::SATA_Processing_Delay;//The overall hardware and software processing delay to send/receive a SATA message in nanoseconds
bool HostParameterSet::Enable_ResponseTime_Logging = false;
bool HostParameterSet::Enable_PerRequest_Logging = false;
sim_time_type HostParameterSet::ResponseTime_Logging_Period_Length = 400000;//nanoseconds
std::string HostParameterSet::Input_file_path;
std::vector<IOFlowParameterSet*> HostParameterSet::IO_Flow_Definitions;

void HostParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "Host_Parameter_Set";
	xmlwriter.WriteOpenTag(tmp);

	std::string attr = "PCIe_Lane_Bandwidth";
	std::string val = std::to_string(PCIe_Lane_Bandwidth);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "PCIe_Lane_Count";
	val = std::to_string(PCIe_Lane_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "SATA_Processing_Delay";
	val = std::to_string(SATA_Processing_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Enable_PerRequest_Logging";
	val = (Enable_PerRequest_Logging ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Enable_ResponseTime_Logging";
	val = (Enable_ResponseTime_Logging ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "ResponseTime_Logging_Period_Length";
	val = std::to_string(ResponseTime_Logging_Period_Length);
	xmlwriter.WriteAttributeString(attr, val);

	xmlwriter.WriteCloseTag();
}

void HostParameterSet::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	try {
		/* The scalars HostParameterSet reads. */
		static const std::set<std::string> kHostScalars = {
			"Enable_PerRequest_Logging", "Enable_ResponseTime_Logging", "PCIe_Lane_Bandwidth",
			"PCIe_Lane_Count", "ResponseTime_Logging_Period_Length", "SATA_Processing_Delay"
		};
		Utils::WarnOnDuplicateXmlElements(node, "Host_Parameter_Set", kHostScalars);
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "PCIe_Lane_Bandwidth") == 0) {
				std::string val = param->value();
				PCIe_Lane_Bandwidth = std::stod(val);
				if (!std::isfinite(PCIe_Lane_Bandwidth) || PCIe_Lane_Bandwidth <= 0) {
					PRINT_ERROR("PCIe_Lane_Bandwidth must be a finite, strictly positive number; got '" << val << "'")
				}
			} else if (strcmp(param->name(), "PCIe_Lane_Count") == 0) {
				std::string val = param->value();
				if (!val.empty() && val[0] == '-') {
					PRINT_ERROR("PCIe_Lane_Count must be a positive integer; got '" << val << "'")
				}
				unsigned long parsed = std::stoul(val);
				if (parsed == 0 || parsed > std::numeric_limits<unsigned int>::max()) {
					PRINT_ERROR("PCIe_Lane_Count must be positive and representable as a 32-bit unsigned integer; got '" << val << "'")
				}
				PCIe_Lane_Count = static_cast<unsigned int>(parsed);
			} else if (strcmp(param->name(), "SATA_Processing_Delay") == 0) {
				std::string val = param->value();
				if (!val.empty() && val[0] == '-') {
					/* std::stoul accepts a leading '-' and wraps it into a huge
					 * unsigned value instead of throwing; reject explicitly so a
					 * negative delay cannot silently become a near-maximum one. */
					PRINT_ERROR("SATA_Processing_Delay must be a nonnegative simulation time; got '" << val << "'")
				}
				SATA_Processing_Delay = std::stoul(val);
			} else if (strcmp(param->name(), "Enable_PerRequest_Logging") == 0) {
				Enable_PerRequest_Logging = ParseStrictBoolean(param->value(), "Enable_PerRequest_Logging");
			} else if (strcmp(param->name(), "Enable_ResponseTime_Logging") == 0) {
				Enable_ResponseTime_Logging = ParseStrictBoolean(param->value(), "Enable_ResponseTime_Logging");
			} else if (strcmp(param->name(), "ResponseTime_Logging_Period_Length") == 0) {
				std::string val = param->value();
				if (!val.empty() && val[0] == '-') {
					PRINT_ERROR("ResponseTime_Logging_Period_Length must be a nonnegative simulation time; got '" << val << "'")
				}
				ResponseTime_Logging_Period_Length = std::stoul(val);
			}
		}
		/* Required only when periodic response-time logging is actually enabled;
		 * a disabled flow never reads this value, so zero (or the default) is
		 * fine when logging is off. */
		if (Enable_ResponseTime_Logging && ResponseTime_Logging_Period_Length == 0) {
			PRINT_ERROR("ResponseTime_Logging_Period_Length must be strictly positive when Enable_ResponseTime_Logging is true")
		}
	} catch (...) {
		PRINT_ERROR("Error in the Host_Parameter_Set!")
	}
}
