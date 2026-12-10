#include<algorithm>
#include<cstring>
#include<set>
#include<sstream>
#include "StreamParameterSet.h"
#include "../utils/XmlDuplicateCheck.h"

namespace {
	template <typename T>
	T* DeepCopyArray(T* source, int count)
	{
		if (source == nullptr || count <= 0) {
			return nullptr;
		}
		T* copy = new T[count];
		std::memcpy(copy, source, sizeof(T) * count);
		return copy;
	}

	/* Replaces four identical char tmp[1000] + strncpy + strtok sites.
	 * strncpy(dest, src, n) does not null-terminate dest when src's own
	 * length is >= n -- the four sites this replaces then handed that
	 * possibly-unterminated buffer straight to strtok, which would read
	 * past the fixed 1000-byte buffer looking for a terminator that was
	 * never written (-Wstringop-truncation; a real over-read for an
	 * attribute value of 1000 characters or more, e.g. a large
	 * comma-separated Channel_IDs/Chip_IDs/Die_IDs/Plane_IDs list).
	 * std::string has no such fixed bound to overrun, and istringstream's
	 * own comma-delimited std::getline matches strtok's original
	 * behavior exactly for this input shape (sequences of ","-separated
	 * integers, no empty-field handling attempted either way). Malformed
	 * (non-numeric) input is left exactly as unforgiving as it already
	 * was: std::stoi still throws, uncaught, same as the original code's
	 * own call to it.
	 */
	std::set<int> ParseCommaSeparatedIntSet(const std::string& value)
	{
		std::set<int> ids;
		std::istringstream iss(value);
		std::string id;
		while (std::getline(iss, id, ',')) {
			ids.insert(std::stoi(id));
		}
		return ids;
	}
}

StreamParameterSet::StreamParameterSet(const StreamParameterSet& other) :
	Device_Level_Data_Caching_Mode(other.Device_Level_Data_Caching_Mode),
	Host_Completion_Check_Mode_(other.Host_Completion_Check_Mode_),
	Host_Completion_Check_Delay(other.Host_Completion_Check_Delay),
	Host_Request_Submission_Delay(other.Host_Request_Submission_Delay),
	Channel_IDs(other.owns_id_arrays_ ? DeepCopyArray(other.Channel_IDs, other.Channel_No) : other.Channel_IDs),
	Chip_IDs(other.owns_id_arrays_ ? DeepCopyArray(other.Chip_IDs, other.Chip_No) : other.Chip_IDs),
	Die_IDs(other.owns_id_arrays_ ? DeepCopyArray(other.Die_IDs, other.Die_No) : other.Die_IDs),
	Plane_IDs(other.owns_id_arrays_ ? DeepCopyArray(other.Plane_IDs, other.Plane_No) : other.Plane_IDs),
	Initial_Occupancy_Percentage(other.Initial_Occupancy_Percentage),
	Channel_No(other.Channel_No), Chip_No(other.Chip_No), Die_No(other.Die_No), Plane_No(other.Plane_No),
	Address_Range_Start(other.Address_Range_Start),
	Address_Range_End(other.Address_Range_End),
	owns_id_arrays_(other.owns_id_arrays_)
{
}

StreamParameterSet& StreamParameterSet::operator=(const StreamParameterSet& other)
{
	if (this == &other) {
		return *this;
	}
	flash_channel_ID_type* new_channel_ids = other.owns_id_arrays_ ? DeepCopyArray(other.Channel_IDs, other.Channel_No) : other.Channel_IDs;
	flash_chip_ID_type* new_chip_ids = other.owns_id_arrays_ ? DeepCopyArray(other.Chip_IDs, other.Chip_No) : other.Chip_IDs;
	flash_die_ID_type* new_die_ids = other.owns_id_arrays_ ? DeepCopyArray(other.Die_IDs, other.Die_No) : other.Die_IDs;
	flash_plane_ID_type* new_plane_ids = other.owns_id_arrays_ ? DeepCopyArray(other.Plane_IDs, other.Plane_No) : other.Plane_IDs;

	if (owns_id_arrays_) {
		delete[] Channel_IDs;
		delete[] Chip_IDs;
		delete[] Die_IDs;
		delete[] Plane_IDs;
	}

	Device_Level_Data_Caching_Mode = other.Device_Level_Data_Caching_Mode;
	Host_Completion_Check_Mode_ = other.Host_Completion_Check_Mode_;
	Host_Completion_Check_Delay = other.Host_Completion_Check_Delay;
	Host_Request_Submission_Delay = other.Host_Request_Submission_Delay;
	Channel_IDs = new_channel_ids;
	Chip_IDs = new_chip_ids;
	Die_IDs = new_die_ids;
	Plane_IDs = new_plane_ids;
	Initial_Occupancy_Percentage = other.Initial_Occupancy_Percentage;
	Channel_No = other.Channel_No;
	Chip_No = other.Chip_No;
	Die_No = other.Die_No;
	Plane_No = other.Plane_No;
	Address_Range_Start = other.Address_Range_Start;
	Address_Range_End = other.Address_Range_End;
	owns_id_arrays_ = other.owns_id_arrays_;
	return *this;
}

StreamParameterSet::~StreamParameterSet()
{
	if (owns_id_arrays_) {
		delete[] Channel_IDs;
		delete[] Chip_IDs;
		delete[] Die_IDs;
		delete[] Plane_IDs;
	}
}

void StreamParameterSet::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	std::string attr = "Device_Level_Data_Caching_Mode";
	std::string val;

	switch (Device_Level_Data_Caching_Mode) {
	case SSD_Components::Caching_Mode::TURNED_OFF:
		val = "TURNED_OFF";
		break;
	case SSD_Components::Caching_Mode::READ_CACHE:
		val = "READ_CACHE";
		break;
	case SSD_Components::Caching_Mode::WRITE_CACHE:
		val = "WRITE_CACHE";
		break;
	case SSD_Components::Caching_Mode::WRITE_READ_CACHE:
		val = "WRITE_READ_CACHE";
		break;
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Channel_IDs";
	val = "";
	for (int i = 0; i < Channel_No; i++) {
		if (i > 0) {
			val += ",";
		}
		val += std::to_string(Channel_IDs[i]);
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Chip_IDs";
	val = "";
	for (int i = 0; i < Chip_No; i++) {
		if (i > 0) {
			val += ",";
		}
		val += std::to_string(Chip_IDs[i]);
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Die_IDs";
	val = "";
	for (int i = 0; i < Die_No; i++) {
		if (i > 0) {
			val += ",";
		}
		val += std::to_string(Die_IDs[i]);
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Plane_IDs";
	val = "";
	for (int i = 0; i < Plane_No; i++) {
		if (i > 0) {
			val += ",";
		}
		val += std::to_string(Plane_IDs[i]);
	}
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Initial_Occupancy_Percentage";
	val = std::to_string(Initial_Occupancy_Percentage);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Host_Completion_Check_Mode";
	val = (Host_Completion_Check_Mode_ == Host_Completion_Check_Mode::POLLING) ? "POLLING" : "INTERRUPT";
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Host_Completion_Check_Delay";
	val = std::to_string(Host_Completion_Check_Delay);
	xmlwriter.WriteAttributeString(attr, val);

	attr = "Host_Request_Submission_Delay";
	val = std::to_string(Host_Request_Submission_Delay);
	xmlwriter.WriteAttributeString(attr, val);
}

void StreamParameterSet::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	/* The scalars StreamParameterSet reads. */
	static const std::set<std::string> kStreamScalars = {
		"Channel_IDs", "Chip_IDs", "Device_Level_Data_Caching_Mode", "Die_IDs",
		"Host_Completion_Check_Delay", "Host_Completion_Check_Mode",
		"Host_Request_Submission_Delay", "Initial_Occupancy_Percentage", "Plane_IDs"
	};
	/* ONLY this block's own node.  Stream fields are read either from a real
	 * <Stream_Details> element or -- in the legacy layout -- directly from the
	 * flow element, and in that second case IOFlowParameterSet has already
	 * scanned that node with a set that includes these same fields.  Scanning it
	 * again here is what used to need a process-wide registry to suppress; not
	 * scanning it is simpler and leaves no state to leak between documents. */
	if (node != nullptr && node->name() != nullptr
		&& strcmp(node->name(), "Stream_Details") == 0) {
		Utils::WarnOnDuplicateXmlElements(node, "Stream_Details", kStreamScalars);
	}
	// This function is the only place that heap-allocates Channel_IDs/Chip_IDs/
	// Die_IDs/Plane_IDs (via new[] below); setting the flag here, unconditionally,
	// marks this object as owning whichever of those four end up non-null once
	// parsing finishes -- correct even when the XML omits some of the four
	// fields, since the destructor's delete[] on a still-null pointer is a no-op.
	owns_id_arrays_ = true;
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Device_Level_Data_Caching_Mode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "TURNED_OFF") == 0) {
					Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::TURNED_OFF;
				}
				else if (strcmp(val.c_str(), "WRITE_CACHE") == 0) {
					Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::WRITE_CACHE;
				}
				else if (strcmp(val.c_str(), "READ_CACHE") == 0) {
					Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::READ_CACHE;
				}
				else if (strcmp(val.c_str(), "WRITE_READ_CACHE") == 0) {
					Device_Level_Data_Caching_Mode = SSD_Components::Caching_Mode::WRITE_READ_CACHE;
				}
				else {
					PRINT_ERROR("Wrong caching mode definition for input flow")
				}
			}
			else if (strcmp(param->name(), "Channel_IDs") == 0) {
				std::set<int> ids = ParseCommaSeparatedIntSet(param->value());
				Channel_No = (int)ids.size();
				Channel_IDs = new flash_block_ID_type[Channel_No];
				int i = 0;
				for (auto it = ids.begin(); it != ids.end(); it++) {
					Channel_IDs[i++] = *it;
				}
			}
			else if (strcmp(param->name(), "Chip_IDs") == 0) {
				std::set<int> ids = ParseCommaSeparatedIntSet(param->value());
				Chip_No = (int)ids.size();
				Chip_IDs = new flash_block_ID_type[Chip_No];
				int i = 0;
				for (auto it = ids.begin(); it != ids.end(); it++) {
					Chip_IDs[i++] = *it;
				}
			}
			else if (strcmp(param->name(), "Die_IDs") == 0) {
				std::set<int> ids = ParseCommaSeparatedIntSet(param->value());
				Die_No = (int)ids.size();
				Die_IDs = new flash_block_ID_type[Die_No];
				int i = 0;
				for (auto it = ids.begin(); it != ids.end(); it++) {
					Die_IDs[i++] = *it;
				}
			}
			else if (strcmp(param->name(), "Plane_IDs") == 0) {
				std::set<int> ids = ParseCommaSeparatedIntSet(param->value());
				Plane_No = (int)ids.size();
				Plane_IDs = new flash_block_ID_type[Plane_No];
				int i = 0;
				for (auto it = ids.begin(); it != ids.end(); it++) {
					Plane_IDs[i++] = *it;
				}
			}
			else if (strcmp(param->name(), "Initial_Occupancy_Percentage") == 0) {
				std::string val = param->value();
				/* A5.5 P5-9.  Initial_Occupancy_Percentage is unsigned, and std::stoul
				 * accepts a leading '-' by wrapping the negated value into the unsigned
				 * range instead of rejecting it (that is strtoul's own documented
				 * behavior, which std::stoul inherits) -- "-5" silently becomes a huge
				 * positive number here, not an error. FTL::PerformPrecondition's own
				 * range check would still catch the wrapped result (it is nowhere near
				 * 0-100), but with a diagnostic naming that huge garbage value instead
				 * of the "-5" the user actually wrote. Checked here, at the point the
				 * sign is still visible, so the diagnostic names the real input. */
				if (!val.empty() && val[0] == '-') {
					PRINT_ERROR("Initial_Occupancy_Percentage must not be negative, but got \"" << val << "\".")
				}
				Initial_Occupancy_Percentage = std::stoul(val);
				if (Initial_Occupancy_Percentage > 100) {
					PRINT_ERROR("Initial_Occupancy_Percentage must be between 0 and 100, but got "
						<< Initial_Occupancy_Percentage << ".")
				}
			}
			else if (strcmp(param->name(), "Host_Completion_Check_Mode") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (strcmp(val.c_str(), "POLLING") == 0) {
					Host_Completion_Check_Mode_ = Host_Completion_Check_Mode::POLLING;
				}
				else if (strcmp(val.c_str(), "INTERRUPT") == 0) {
					Host_Completion_Check_Mode_ = Host_Completion_Check_Mode::INTERRUPT;
				}
			}
			else if (strcmp(param->name(), "Host_Completion_Check_Delay") == 0) {
				std::string val = param->value();
				Host_Completion_Check_Delay = std::stoull(val);
			}
			else if (strcmp(param->name(), "Host_Request_Submission_Delay") == 0) {
				std::string val = param->value();
				Host_Request_Submission_Delay = std::stoull(val);
			}
		}
	}
	catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set!")
	}
}
