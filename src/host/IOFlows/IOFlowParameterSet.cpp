#include "IOFlowParameterSet.h"
#include "../../utils/XmlDuplicateCheck.h"
#include <string>
#include <set>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <cmath>

uint64_t IOFlowParameterSetSynthetic::ParseUnsigned64(const char* parameter, const std::string& text)
{
	size_t consumed = 0;
	unsigned long long parsed = 0;
	// stoull wraps a leading minus into a large positive value instead of
	// rejecting it, so the sign is checked before conversion, not after.
	if (text.find('-') != std::string::npos) {
		throw std::out_of_range(std::string(parameter) + ": must not be negative: \"" + text + "\"");
	}
	try {
		parsed = std::stoull(text, &consumed);
	} catch (const std::invalid_argument&) {
		throw std::invalid_argument(std::string(parameter) + ": not a number: \"" + text + "\"");
	} catch (const std::out_of_range&) {
		throw std::out_of_range(std::string(parameter) + ": out of range: \"" + text + "\"");
	}
	while (consumed < text.size() && isspace((unsigned char)text[consumed])) consumed++;
	if (consumed != text.size()) {
		throw std::invalid_argument(std::string(parameter) + ": trailing characters: \"" + text + "\"");
	}
	return (uint64_t)parsed;
}

unsigned int IOFlowParameterSetSynthetic::ParseUnsigned32(const char* parameter, const std::string& text)
{
	const uint64_t wide = ParseUnsigned64(parameter, text);
	if (wide > (uint64_t)std::numeric_limits<unsigned int>::max()) {
		throw std::out_of_range(std::string(parameter) + ": exceeds 32 bits: \"" + text + "\"");
	}
	return (unsigned int)wide;
}

sim_time_type IOFlowParameterSetSynthetic::AverageInterArrivalTimeNanoSec(uint64_t bandwidth_bytes_per_sec,
	unsigned int average_request_size_sectors)
{
	if (bandwidth_bytes_per_sec == 0) {
		return 0;
	}
	/* Bytes per request over bytes per second. The old integer requests-per-second rate
	 * truncated to 0 for large requests and the division then raised SIGFPE. */
	const double nanoseconds = (double)average_request_size_sectors * (double)SECTOR_SIZE_IN_BYTE
		* (double)NanoSecondCoeff / (double)bandwidth_bytes_per_sec;
	const double max_time = (double)std::numeric_limits<sim_time_type>::max();
	if (nanoseconds >= max_time) {
		return std::numeric_limits<sim_time_type>::max();
	}
	return (sim_time_type)nanoseconds;
}

namespace {
// Trim ASCII whitespace from both ends; the XML text of <Flag> true </Flag> carries it.
std::string TrimAscii(const std::string& text)
{
	size_t b = 0, e = text.size();
	while (b < e && isspace((unsigned char)text[b])) b++;
	while (e > b && isspace((unsigned char)text[e - 1])) e--;
	return text.substr(b, e - b);
}
}

bool IOFlowParameterSet::ParseBoolean(const char* parameter, const std::string& text)
{
	/* One spelling rule for every AI workload parser.  They had two, and both were
	 * silently wrong on plausible input: MoE used (v != "false"), so FALSE and 0 were
	 * TRUE, and KvGen accepted only true/TRUE/1, so True and False were both FALSE.
	 * Case-insensitive true/false/1/0 after trimming; anything else is refused. */
	std::string val = TrimAscii(text);
	std::transform(val.begin(), val.end(), val.begin(), ::tolower);
	if (val == "true" || val == "1") return true;
	if (val == "false" || val == "0") return false;
	throw std::invalid_argument(std::string(parameter)
		+ ": expected true, false, 1 or 0 (case-insensitive), but found \"" + text + "\"");
}

double IOFlowParameterSet::ParseFiniteDouble(const char* parameter, const std::string& text)
{
	const std::string val = TrimAscii(text);
	size_t consumed = 0;
	double parsed = 0.0;
	try {
		parsed = std::stod(val, &consumed);
	} catch (const std::invalid_argument&) {
		throw std::invalid_argument(std::string(parameter) + ": not a number: \"" + text + "\"");
	} catch (const std::out_of_range&) {
		throw std::out_of_range(std::string(parameter) + ": out of range: \"" + text + "\"");
	}
	if (consumed != val.size()) {
		throw std::invalid_argument(std::string(parameter) + ": trailing characters: \"" + text + "\"");
	}
	// stod parses "inf" and "nan"; neither can be a service time, a rate or a ratio.
	if (!std::isfinite(parsed)) {
		throw std::out_of_range(std::string(parameter) + ": must be finite: \"" + text + "\"");
	}
	return parsed;
}

double IOFlowParameterSet::ParseNonNegativeDouble(const char* parameter, const std::string& text)
{
	const double parsed = ParseFiniteDouble(parameter, text);
	if (parsed < 0.0) {
		throw std::out_of_range(std::string(parameter) + ": must not be negative: \"" + text + "\"");
	}
	return parsed;
}

const std::set<std::string>& IOFlowParameterSet::SharedFlowElements()
{
	/* What IOFlowParameterSet::DeserializeFromXml and StreamParameterSet read off a
	 * flow node, plus the two FDP scalars every shipped workload carries.  The FDP
	 * pair is accepted here because every committed fixture states it; note that only
	 * IOFlowParameterSetSynthetic actually parses it, so for the AI flows it stays at
	 * its default.  Accepting it preserves those fixtures; parsing it is a separate
	 * question and is deliberately NOT changed in this phase. */
	static const std::set<std::string> shared = {
		"Priority_Class", "Stream_Details",
		"FDPReclaimGroupIdentifier", "FDPPlacementHandle",
		"Channel_IDs", "Chip_IDs", "Die_IDs", "Plane_IDs",
		"Device_Level_Data_Caching_Mode", "Initial_Occupancy_Percentage",
		"Host_Completion_Check_Mode", "Host_Completion_Check_Delay",
		"Host_Request_Submission_Delay",
	};
	return shared;
}

void IOFlowParameterSet::RequireKnownElements(rapidxml::xml_node<>* node, const char* section,
	const std::set<std::string>& own)
{
	const std::set<std::string>& shared = SharedFlowElements();
	for (auto p = node->first_node(); p; p = p->next_sibling()) {
		const std::string name = p->name();
		if (name.empty()) continue;
		if (own.count(name) != 0 || shared.count(name) != 0) continue;
		throw std::invalid_argument(std::string(section) + ": unknown element <" + name
			+ ">. A misspelt element was silently ignored before, so the header default "
			"applied and nothing said so.");
	}
}

void IOFlowParameterSet::RequireDefaultFdpFields(rapidxml::xml_node<>* node, const char* section)
{
	for (auto p = node->first_node(); p; p = p->next_sibling()) {
		const char* n = p->name();
		const bool is_rg = strcmp(n, "FDPReclaimGroupIdentifier") == 0;
		const bool is_ph = strcmp(n, "FDPPlacementHandle") == 0;
		if (!is_rg && !is_ph) continue;
		const std::string v = p->value() ? p->value() : "";
		// Parsed strictly, so a malformed value is reported rather than read as zero.
		const unsigned int parsed = IOFlowParameterSetSynthetic::ParseUnsigned32(n, v);
		if (parsed != 0) {
			throw std::invalid_argument(std::string(section) + ": <" + n + "> is "
				+ std::to_string(parsed) + ", but this flow does not carry a configured FDP "
				"placement identifier -- the value never reaches the device, which always "
				"sees 0. Only 0 is accepted here; remove the element or set it to 0.");
		}
	}
}

//All serialization and deserialization functions should be replaced by a C++ reflection implementation
void IOFlowParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string attr = "Priority_Class";
	std::string val;
	switch (Priority_Class) {
		case IOFlowPriorityClass::URGENT:
			val = "URGENT";
			break;
		case IOFlowPriorityClass::HIGH:
			val = "HIGH";
			break;
		case IOFlowPriorityClass::MEDIUM:
			val = "MEDIUM";
			break;
		case IOFlowPriorityClass::LOW:
			val = "LOW";
			break;
		default:
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	// Keep stream partitioning fields grouped under Stream_Details.
	std::string stream_details_tag = "Stream_Details";
	xmlwriter.WriteOpenTag(stream_details_tag);
	Stream_Details.SerializeToXml(xmlwriter);
	xmlwriter.WriteCloseTag();
}

void IOFlowParameterSet::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	/* Every scalar any flow parser reads off this node: the base's own, those of
	 * all derived flow parameter sets -- a field the derived parser recognizes is
	 * recognized here, because the base is where the check runs -- and the stream
	 * fields, which the legacy layout puts directly under the flow element.
	 * Stream_Details and Zone_Mgmt_Script are absent: they are structure. */
	static const std::set<std::string> kFlowScalars = {
		"Active_Session_Slots", "Address_Alignment_Unit", "Address_Distribution",
		"Address_Layout_Seed", "Address_Space_Sector_Count", "Address_Space_Start_Sector",
		"Alloc_Granularity", "Average_No_of_Reqs_in_Queue", "Average_Request_Size", "Bandwidth",
		"Block_Tokens", "Bytes_Per_Token", "Channel_IDs", "Chip_IDs", "Compute_Interval_Nano_Sec",
		"Connector_ms_Per_Chunk", "Decode_Base_ms", "Decode_Start_ms", "Decode_ms_Per_1k",
		"Device_Level_Data_Caching_Mode", "Die_IDs", "Dispatch_Put_us", "Eviction",
		"FDPPlacementHandle", "FDPReclaimGroupIdentifier", "Fetches_Out", "File_Path",
		"First_Wave_Start_Nano_Sec", "Force_Output_Tokens", "Fs_Model",
		"Generated_Aligned_Addresses", "Gpu_Cache_Experts", "Gpu_Cache_Per_Layer", "Gpu_KV_Tokens",
		"Gpu_Policy", "Gpu_Sched", "Gpu_Tier_Tokens", "Host_Cache_Experts",
		"Host_Completion_Check_Delay", "Host_Completion_Check_Mode", "Host_Per_Expert_us",
		"Host_Request_Submission_Delay", "Hot_Fraction", "IO_Threads", "Immediate_Visibility",
		"Initial_Occupancy_Percentage", "LBA", "Latency_Out", "Layer_Compute_us",
		"Layers_Per_Session", "Limit", "Lookahead_Layers", "Max_Concurrent_Requests",
		"Max_IO_Sectors", "Max_Inflight_Experts", "Max_Output_Tokens", "Max_Outstanding_Requests",
		"Model", "Percentage_To_Be_Executed", "Percentage_of_Hot_Region", "Placement", "Plane_IDs",
		"Prefill_Fixed_ms", "Prefill_Tok_Per_s", "Priority_Class", "Read_Percentage",
		"Read_Svc_Bandwidth_mbps", "Read_Svc_Overhead_us", "Record_Path_Prefix", "Regions",
		"Request_Size_Distribution", "Request_Size_Sectors", "Requests_Per_Layer", "Retain_GB",
		"Saturate_Admission", "Save_Decode_Cache", "Sched_Block_Tokens", "Sched_Pipeline_Steps",
		"Sched_Prefill_Tok_Per_s", "Sched_Token_Budget", "Seed", "Session_Slot_Index", "Ssd_Count",
		"Steps_Out", "Stop_Time", "Store_Order", "Synthetic_Generator_Type", "Time_Scale",
		"Total_Requests_To_Generate", "Tpot_ms", "Trace", "Trace_Format", "Unlink_Overhead_us",
		"Unlink_mbps", "Variance_Request_Size", "Wave_Count", "Wave_Interval_Nano_Sec",
		"Working_Set_Percentage", "Xfer_KiB", "ZNS_Active_Zones", "ZNS_Preconditioning_Distribution",
		"ZNS_Reset_When_Full", "ZNS_Starting_Zone_Id", "ZNS_Use_Zone_Append"
	};
	Utils::WarnOnDuplicateXmlElements(node, "IO_Flow_Parameter_Set", kFlowScalars);
	try {
		// Backward-compatible parsing:
		// 1) preferred: nested <Stream_Details>...</Stream_Details>
		// 2) legacy: stream fields directly under the IO flow node
		bool stream_details_found = false;
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Priority_Class") == 0)
			{
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "URGENT") == 0) {
					Priority_Class = IOFlowPriorityClass::URGENT;
				} else if (strcmp(val.c_str(), "HIGH") == 0) {
					Priority_Class = IOFlowPriorityClass::HIGH;
				} else if (strcmp(val.c_str(), "MEDIUM") == 0) {
					Priority_Class = IOFlowPriorityClass::MEDIUM;
				} else if (strcmp(val.c_str(), "LOW") == 0) {
					Priority_Class = IOFlowPriorityClass::LOW;
				} else {
					PRINT_ERROR("Wrong priority class definition for input flow")
				}
			}
			else if (strcmp(param->name(), "Stream_Details") == 0)
			{
				Stream_Details.DeserializeFromXml(param);
				stream_details_found = true;
			}
		}
		if (!stream_details_found) {
			Stream_Details.DeserializeFromXml(node);
		}
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set!")
	}
}

void IOFlowParameterSetSynthetic::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string tmp;
	tmp = "IO_Flow_Parameter_Set_Synthetic";
	xmlwriter.WriteOpenTag(tmp);
	IOFlowParameterSet::SerializeToXml(xmlwriter);

	std::string attr = "Working_Set_Percentage";
	std::string val = std::to_string(Working_Set_Percentage);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Synthetic_Generator_Type";
	switch (Synthetic_Generator_Type) {
		case Utils::Request_Generator_Type::BANDWIDTH:
			val = "BANDWIDTH";
			break;
		case Utils::Request_Generator_Type::QUEUE_DEPTH:
			val = "QUEUE_DEPTH";
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Read_Percentage";
	val = std::to_string(Read_Percentage);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Address_Distribution";
	switch (Address_Distribution) {
		case Utils::Address_Distribution_Type::STREAMING:
			val = "STREAMING";
			break;
		case Utils::Address_Distribution_Type::RANDOM_HOTCOLD:
			val = "RANDOM_HOTCOLD";
			break;
		case Utils::Address_Distribution_Type::RANDOM_UNIFORM:
			val = "RANDOM_UNIFORM";
			break;
		case Utils::Address_Distribution_Type::MIXED_STREAMING_RANDOM:
			/* Confirmed unreachable for THIS field -- Address_Distribution's
			 * own parser just above only ever assigns STREAMING/RANDOM_HOTCOLD/
			 * RANDOM_UNIFORM (anything else is rejected with PRINT_ERROR before
			 * parsing completes) and its own default is RANDOM_UNIFORM, never
			 * this value. Added only for switch exhaustiveness, matching this
			 * enum's OTHER use (WorkloadStatistics::Address_distribution_type,
			 * a different field, where this value IS the live default) so a
			 * reader never has to guess what this case's own string would be. */
			val = "MIXED_STREAMING_RANDOM";
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);
	 

	attr = "Percentage_of_Hot_Region";
	val = std::to_string(Percentage_of_Hot_Region);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Generated_Aligned_Addresses";
	val = (Generated_Aligned_Addresses ? "true" : "false");
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Address_Alignment_Unit";
	val = std::to_string(Address_Alignment_Unit);
	xmlwriter.WriteAttributeString(attr, val);
	
	attr = "Request_Size_Distribution";
	switch (Request_Size_Distribution) {
		case Utils::Request_Size_Distribution_Type::FIXED:
			val = "FIXED";
			break;
		case Utils::Request_Size_Distribution_Type::NORMAL:
			val = "NORMAL";
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Average_Request_Size";
	val = std::to_string(Average_Request_Size);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Variance_Request_Size";
	val = std::to_string(Variance_Request_Size);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Seed";
	val = std::to_string(Seed);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Average_No_of_Reqs_in_Queue";
	val = std::to_string(Average_No_of_Reqs_in_Queue);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Bandwidth";
	val = std::to_string(Bandwidth);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Stop_Time";
	val = std::to_string(Stop_Time);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "Total_Requests_To_Generate";
	val = std::to_string(Total_Requests_To_Generate);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "FDPReclaimGroupIdentifier";
	val = std::to_string(FDPReclaimGroupIdentifier);
	xmlwriter.WriteAttributeString(attr, val);


	attr = "FDPPlacementHandle";
	val = std::to_string(FDPPlacementHandle);
	xmlwriter.WriteAttributeString(attr, val);

	xmlwriter.WriteCloseTag();
}

void IOFlowParameterSetSynthetic::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	IOFlowParameterSet::DeserializeFromXml(node);
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Working_Set_Percentage") == 0) {
				std::string val = param->value();
				Working_Set_Percentage = ParseUnsigned32("Working_Set_Percentage", val);
			} else if (strcmp(param->name(), "Synthetic_Generator_Type") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "BANDWIDTH") == 0) {
					Synthetic_Generator_Type = Utils::Request_Generator_Type::BANDWIDTH;
				} else if (strcmp(val.c_str(), "QUEUE_DEPTH") == 0) {
					Synthetic_Generator_Type = Utils::Request_Generator_Type::QUEUE_DEPTH;
				} else {
					PRINT_ERROR("Unknown synthetic generator type specified in the input file")
				}
			} else if (strcmp(param->name(), "Read_Percentage") == 0) {
				std::string val = param->value();
				Read_Percentage = ParseUnsigned32("Read_Percentage", val);
			} else if (strcmp(param->name(), "Address_Distribution") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "STREAMING") == 0) {
					Address_Distribution = Utils::Address_Distribution_Type::STREAMING;
				} else if (strcmp(val.c_str(), "RANDOM_HOTCOLD") == 0) {
					Address_Distribution = Utils::Address_Distribution_Type::RANDOM_HOTCOLD;
				} else if (strcmp(val.c_str(), "RANDOM_UNIFORM") == 0) {
					Address_Distribution = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
				} else {
					PRINT_ERROR("Wrong address distribution type for input synthetic flow")
				}
			} else if (strcmp(param->name(), "Percentage_of_Hot_Region") == 0) {
				std::string val = param->value();
				Percentage_of_Hot_Region = ParseUnsigned32("Percentage_of_Hot_Region", val);
			} else if (strcmp(param->name(), "Generated_Aligned_Addresses") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Generated_Aligned_Addresses = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Address_Alignment_Unit") == 0) {
				std::string val = param->value();
				Address_Alignment_Unit = ParseUnsigned32("Address_Alignment_Unit", val);
			} else if (strcmp(param->name(), "Request_Size_Distribution") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "FIXED") == 0) {
					Request_Size_Distribution = Utils::Request_Size_Distribution_Type::FIXED;
				} else if (strcmp(val.c_str(), "NORMAL") == 0) {
					Request_Size_Distribution = Utils::Request_Size_Distribution_Type::NORMAL;
				} else {
					PRINT_ERROR("Wrong request size distribution type for input synthetic flow")
				}
			} else if (strcmp(param->name(), "Average_Request_Size") == 0) {
				std::string val = param->value();
				Average_Request_Size = ParseUnsigned32("Average_Request_Size", val);
			} else if (strcmp(param->name(), "Variance_Request_Size") == 0) {
				std::string val = param->value();
				Variance_Request_Size = ParseUnsigned32("Variance_Request_Size", val);
			} else if (strcmp(param->name(), "Seed") == 0) {
				std::string val = param->value();
				Seed = std::stoi(val);
			} else if (strcmp(param->name(), "Average_No_of_Reqs_in_Queue") == 0) {
				std::string val = param->value();
				Average_No_of_Reqs_in_Queue = ParseUnsigned32("Average_No_of_Reqs_in_Queue", val);
			} else if (strcmp(param->name(), "Bandwidth") == 0) {
				std::string val = param->value();
				Bandwidth = ParseUnsigned64("Bandwidth", val);
			} else if (strcmp(param->name(), "Stop_Time") == 0) {
				std::string val = param->value();
				Stop_Time = std::stoll(val);
			} else if (strcmp(param->name(), "Total_Requests_To_Generate") == 0) {
				std::string val = param->value();
				Total_Requests_To_Generate = ParseUnsigned32("Total_Requests_To_Generate", val);
			} else if (strcmp(param->name(), "FDPPlacementHandle") == 0) {
				std::string val = param->value();
				FDPPlacementHandle = std::stoi(val);
			} else if (strcmp(param->name(), "FDPReclaimGroupIdentifier") == 0) {
				std::string val = param->value();
				FDPReclaimGroupIdentifier = std::stoi(val);
			}
		}
	} catch (const std::exception& error) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_Synthetic: " << error.what())
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_Synthetic!")
	}
}

void IOFlowParameterSetZNS::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	IOFlowParameterSetSynthetic::DeserializeFromXml(node);
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "ZNS_Preconditioning_Distribution") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (val == "STREAMING") {
					ZNS_Preconditioning_Distribution = Utils::Address_Distribution_Type::STREAMING;
				} else if (val == "RANDOM_UNIFORM") {
					ZNS_Preconditioning_Distribution = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
				} else {
					PRINT_ERROR("ZNS_Preconditioning_Distribution must be STREAMING or "
						"RANDOM_UNIFORM, not '" << param->value() << "'. The hot/cold "
						"distributions are not implemented for preconditioning; see N-22.")
				}
			} else if (strcmp(param->name(), "ZNS_Active_Zones") == 0) {
				ZNS_Active_Zones = (uint16_t)std::stoi(param->value());
			} else if (strcmp(param->name(), "ZNS_Starting_Zone_Id") == 0) {
				ZNS_Starting_Zone_Id = (uint32_t)std::stoul(param->value());
			} else if (strcmp(param->name(), "ZNS_Use_Zone_Append") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				ZNS_Use_Zone_Append = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "ZNS_Reset_When_Full") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				ZNS_Reset_When_Full = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Zone_Mgmt_Script_Physical_Writes") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				Zone_Mgmt_Script_Physical_Writes = (val.compare("FALSE") == 0 ? false : true);
			} else if (strcmp(param->name(), "Zone_Mgmt_Script") == 0) {
				for (auto op_node = param->first_node("Op"); op_node; op_node = op_node->next_sibling("Op")) {
					Host_Components::ZnsScriptOp op;
					bool kind_set = false;
					for (auto field = op_node->first_node(); field; field = field->next_sibling()) {
						if (strcmp(field->name(), "Op_Kind") == 0) {
							std::string v = field->value();
							std::transform(v.begin(), v.end(), v.begin(), ::toupper);
							if (v == "WRITE") { op.kind = Host_Components::ZnsScriptOpKind::WRITE; kind_set = true; }
							else if (v == "READ") { op.kind = Host_Components::ZnsScriptOpKind::READ; kind_set = true; }
							else if (v == "ZONE_MGMT_SEND") { op.kind = Host_Components::ZnsScriptOpKind::ZONE_MGMT_SEND; kind_set = true; }
							else if (v == "ZONE_MGMT_RECV") { op.kind = Host_Components::ZnsScriptOpKind::ZONE_MGMT_RECV; kind_set = true; }
							else if (v == "ZONE_APPEND") { op.kind = Host_Components::ZnsScriptOpKind::ZONE_APPEND; kind_set = true; }
							else { PRINT_MESSAGE("[ZNS] unknown <Op_Kind> '" << v << "' in Zone_Mgmt_Script; skipping Op."); }
						} else if (strcmp(field->name(), "Action") == 0) {
							std::string v = field->value();
							std::transform(v.begin(), v.end(), v.begin(), ::toupper);
							if (v == "OPEN") op.action = Host_Components::ZnsScriptAction::OPEN;
							else if (v == "CLOSE") op.action = Host_Components::ZnsScriptAction::CLOSE;
							else if (v == "FINISH") op.action = Host_Components::ZnsScriptAction::FINISH;
							else if (v == "RESET") op.action = Host_Components::ZnsScriptAction::RESET;
							else if (v == "REPORT_ZONES") op.action = Host_Components::ZnsScriptAction::REPORT_ZONES;
							else { PRINT_MESSAGE("[ZNS] unknown <Action> '" << v << "' in Zone_Mgmt_Script Op."); }
						} else if (strcmp(field->name(), "LBA") == 0 || strcmp(field->name(), "Zone_Slba") == 0) {
							op.lba_or_slba = (uint64_t)std::stoull(field->value());
						} else if (strcmp(field->name(), "Sectors") == 0) {
							op.sectors = (unsigned int)std::stoul(field->value());
						}
					}
					if (kind_set) {
						Zone_Mgmt_Script.push_back(op);
					}
				}
			}
		}
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_ZNS_Synthetic!")
	}
}

void IOFlowParameterSetTraceBased::SerializeToXml(Utils::XmlWriter& xmlwriter)
{

	std::string tmp = "IO_Flow_Parameter_Set_Trace_Based";
	xmlwriter.WriteOpenTag(tmp);
	IOFlowParameterSet::SerializeToXml(xmlwriter);

	std::string attr = "File_Path";
	std::string val = File_Path;
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Percentage_To_Be_Executed";
	val = std::to_string(Percentage_To_Be_Executed);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Relay_Count";
	val = std::to_string(Relay_Count);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Time_Unit";
	switch (Time_Unit) {
		case Trace_Time_Unit::PICOSECOND:
			val = "PICOSECOND";
			break;
		case Trace_Time_Unit::NANOSECOND:
			val = "NANOSECOND";
			break;
		case Trace_Time_Unit::MICROSECOND:
			val = "MICROSECOND";
			break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	xmlwriter.WriteCloseTag();
}

void IOFlowParameterSetTraceBased::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	IOFlowParameterSet::DeserializeFromXml(node);

	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Relay_Count") == 0) {
				std::string val = param->value();
				Relay_Count = std::stoi(val);
			} else if (strcmp(param->name(), "Percentage_To_Be_Executed") == 0) {
				std::string val = param->value();
				Percentage_To_Be_Executed = std::stoi(val);
			} else if (strcmp(param->name(), "File_Path") == 0) {
				File_Path = param->value();
			} else if (strcmp(param->name(), "Time_Unit") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "PICOSECOND") == 0) {
					Time_Unit = Trace_Time_Unit::PICOSECOND;
				} else if (strcmp(val.c_str(), "NANOSECOND") == 0) {
					Time_Unit = Trace_Time_Unit::NANOSECOND;
				} else if (strcmp(val.c_str(), "MICROSECOND") == 0) {
					Time_Unit = Trace_Time_Unit::MICROSECOND;
				} else {
					PRINT_ERROR("Wrong time unit specified for the trace based flow")
				}
			}

		}
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_Trace_Based!")
	}
}

void IOFlowParameterSetKVSession::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	xmlwriter.WriteOpenTag("IO_Flow_Parameter_Set_KV_Session");
	IOFlowParameterSet::SerializeToXml(xmlwriter);
	xmlwriter.WriteAttributeString("Session_Slot_Index", std::to_string(Session_Slot_Index));
	xmlwriter.WriteAttributeString("Active_Session_Slots", std::to_string(Active_Session_Slots));
	xmlwriter.WriteAttributeString("Layers_Per_Session", std::to_string(Layers_Per_Session));
	xmlwriter.WriteAttributeString("Requests_Per_Layer", std::to_string(Requests_Per_Layer));
	xmlwriter.WriteAttributeString("Request_Size_Sectors", std::to_string(Request_Size_Sectors));
	xmlwriter.WriteAttributeString("Max_Outstanding_Requests", std::to_string(Max_Outstanding_Requests));
	xmlwriter.WriteAttributeString("Compute_Interval_Nano_Sec", std::to_string(Compute_Interval_Nano_Sec));
	xmlwriter.WriteAttributeString("First_Wave_Start_Nano_Sec", std::to_string(First_Wave_Start_Nano_Sec));
	xmlwriter.WriteAttributeString("Wave_Interval_Nano_Sec", std::to_string(Wave_Interval_Nano_Sec));
	xmlwriter.WriteAttributeString("Wave_Count", std::to_string(Wave_Count));
	xmlwriter.WriteAttributeString("Address_Space_Start_Sector", std::to_string(Address_Space_Start_Sector));
	xmlwriter.WriteAttributeString("Address_Space_Sector_Count", std::to_string(Address_Space_Sector_Count));
	xmlwriter.WriteAttributeString("Address_Layout_Seed", std::to_string(Address_Layout_Seed));
	xmlwriter.WriteAttributeString("Record_Path_Prefix", Record_Path_Prefix);
	xmlwriter.WriteCloseTag();
}

void IOFlowParameterSetKVSession::DeserializeFromXml(rapidxml::xml_node<> *node)
{
	IOFlowParameterSet::DeserializeFromXml(node);
	try {
		/* A5.4-1.  A misspelt element used to be skipped, so the header default
		 * applied and the run measured a configuration nobody asked for. */
		static const std::set<std::string> kOwn = {
			"Session_Slot_Index", "Active_Session_Slots", "Layers_Per_Session",
			"Requests_Per_Layer", "Request_Size_Sectors", "Max_Outstanding_Requests",
			"Compute_Interval_Nano_Sec", "First_Wave_Start_Nano_Sec",
			"Wave_Interval_Nano_Sec", "Wave_Count", "Address_Layout_Seed",
			"Address_Space_Start_Sector", "Address_Space_Sector_Count",
			"Record_Path_Prefix",
		};
		RequireKnownElements(node, "IO_Flow_Parameter_Set_KV_Session", kOwn);
		RequireDefaultFdpFields(node, "IO_Flow_Parameter_Set_KV_Session");
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			std::string val = param->value();
			if (strcmp(param->name(), "Session_Slot_Index") == 0) {
				Session_Slot_Index = IOFlowParameterSetSynthetic::ParseUnsigned32("Session_Slot_Index", val);
			} else if (strcmp(param->name(), "Active_Session_Slots") == 0) {
				Active_Session_Slots = IOFlowParameterSetSynthetic::ParseUnsigned32("Active_Session_Slots", val);
			} else if (strcmp(param->name(), "Layers_Per_Session") == 0) {
				Layers_Per_Session = IOFlowParameterSetSynthetic::ParseUnsigned32("Layers_Per_Session", val);
			} else if (strcmp(param->name(), "Requests_Per_Layer") == 0) {
				Requests_Per_Layer = IOFlowParameterSetSynthetic::ParseUnsigned32("Requests_Per_Layer", val);
			} else if (strcmp(param->name(), "Request_Size_Sectors") == 0) {
				Request_Size_Sectors = IOFlowParameterSetSynthetic::ParseUnsigned32("Request_Size_Sectors", val);
			} else if (strcmp(param->name(), "Max_Outstanding_Requests") == 0) {
				Max_Outstanding_Requests = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_Outstanding_Requests", val);
			} else if (strcmp(param->name(), "Compute_Interval_Nano_Sec") == 0) {
				Compute_Interval_Nano_Sec = (sim_time_type)IOFlowParameterSetSynthetic::ParseUnsigned64("Compute_Interval_Nano_Sec", val);
			} else if (strcmp(param->name(), "First_Wave_Start_Nano_Sec") == 0) {
				First_Wave_Start_Nano_Sec = (sim_time_type)IOFlowParameterSetSynthetic::ParseUnsigned64("First_Wave_Start_Nano_Sec", val);
			} else if (strcmp(param->name(), "Wave_Interval_Nano_Sec") == 0) {
				Wave_Interval_Nano_Sec = (sim_time_type)IOFlowParameterSetSynthetic::ParseUnsigned64("Wave_Interval_Nano_Sec", val);
			} else if (strcmp(param->name(), "Wave_Count") == 0) {
				Wave_Count = IOFlowParameterSetSynthetic::ParseUnsigned32("Wave_Count", val);
			} else if (strcmp(param->name(), "Address_Layout_Seed") == 0) {
				Address_Layout_Seed = IOFlowParameterSetSynthetic::ParseUnsigned32("Address_Layout_Seed", val);
			} else if (strcmp(param->name(), "Address_Space_Start_Sector") == 0) {
				Address_Space_Start_Sector = IOFlowParameterSetSynthetic::ParseUnsigned64("Address_Space_Start_Sector", val);
			} else if (strcmp(param->name(), "Address_Space_Sector_Count") == 0) {
				Address_Space_Sector_Count = IOFlowParameterSetSynthetic::ParseUnsigned64("Address_Space_Sector_Count", val);
			} else if (strcmp(param->name(), "Record_Path_Prefix") == 0) {
				Record_Path_Prefix = val;
			}
		}
	} catch (const std::exception& error) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_KV_Session: " << error.what())
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_KV_Session!")
	}
}
