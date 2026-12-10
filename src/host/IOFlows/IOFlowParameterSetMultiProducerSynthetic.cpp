#include "IOFlowParameterSetMultiProducerSynthetic.h"
#include "../../ssd/FDPPlacementIdentifierType.h"
#include <cstring>
#include <algorithm>

namespace
{
	Utils::Address_Distribution_Type ParseAddressDistribution(const std::string& producer_id, std::string val)
	{
		std::transform(val.begin(), val.end(), val.begin(), ::toupper);
		if (val == "STREAMING") return Utils::Address_Distribution_Type::STREAMING;
		if (val == "RANDOM_UNIFORM") return Utils::Address_Distribution_Type::RANDOM_UNIFORM;
		PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: producer '" << producer_id
			<< "' names an unsupported <Address_Distribution> '" << val << "'. Stage A supports "
			<< "only STREAMING and RANDOM_UNIFORM (RANDOM_HOTCOLD is not implemented for "
			<< "multi-producer flows).")
		return Utils::Address_Distribution_Type::RANDOM_UNIFORM; // unreachable after PRINT_ERROR's exit(1)
	}

	Utils::Request_Size_Distribution_Type ParseSizeDistribution(const std::string& producer_id, std::string val)
	{
		std::transform(val.begin(), val.end(), val.begin(), ::toupper);
		if (val == "FIXED") return Utils::Request_Size_Distribution_Type::FIXED;
		if (val == "NORMAL") return Utils::Request_Size_Distribution_Type::NORMAL;
		PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: producer '" << producer_id
			<< "' names an unsupported <Request_Size_Distribution> '" << val << "'.")
		return Utils::Request_Size_Distribution_Type::FIXED; // unreachable after PRINT_ERROR's exit(1)
	}

	bool ParseBool(const std::string& producer_id, const char* field, std::string val)
	{
		std::transform(val.begin(), val.end(), val.begin(), ::toupper);
		if (val == "TRUE") return true;
		if (val == "FALSE") return false;
		PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: producer '" << producer_id
			<< "' names an invalid boolean '" << val << "' for <" << field << ">.")
		return false; // unreachable after PRINT_ERROR's exit(1)
	}
}

void IOFlowParameterSetMultiProducerSynthetic::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	IOFlowParameterSet::DeserializeFromXml(node);
	try {
		for (auto param = node->first_node(); param; param = param->next_sibling()) {
			if (strcmp(param->name(), "Synthetic_Generator_Type") == 0) {
				std::string val = param->value();
				std::transform(val.begin(), val.end(), val.begin(), ::toupper);
				if (val == "QUEUE_DEPTH") {
					Synthetic_Generator_Type = Utils::Request_Generator_Type::QUEUE_DEPTH;
				} else {
					PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: Stage A supports only "
						"Synthetic_Generator_Type=QUEUE_DEPTH, not '" << val << "'.")
				}
			} else if (strcmp(param->name(), "Average_No_of_Reqs_in_Queue") == 0) {
				Average_No_of_Reqs_in_Queue = IOFlowParameterSetSynthetic::ParseUnsigned32(
					"Average_No_of_Reqs_in_Queue", param->value());
			} else if (strcmp(param->name(), "Stop_Time") == 0) {
				Stop_Time = IOFlowParameterSetSynthetic::ParseUnsigned64("Stop_Time", param->value());
			} else if (strcmp(param->name(), "Producer") == 0) {
				Host_Components::MultiProducerSpec spec;
				bool have_id = false, have_length = false, have_quota = false, have_none_handle = false;
				for (auto field = param->first_node(); field; field = field->next_sibling()) {
					if (strcmp(field->name(), "Producer_Id") == 0) {
						spec.Producer_Id = field->value();
						have_id = true;
					} else if (strcmp(field->name(), "LBA_Range_Start_Offset") == 0) {
						spec.LBA_Range_Start_Offset = IOFlowParameterSetSynthetic::ParseUnsigned64(
							"LBA_Range_Start_Offset", field->value());
					} else if (strcmp(field->name(), "LBA_Range_Length_Sectors") == 0) {
						spec.LBA_Range_Length_Sectors = IOFlowParameterSetSynthetic::ParseUnsigned64(
							"LBA_Range_Length_Sectors", field->value());
						have_length = true;
					} else if (strcmp(field->name(), "Address_Distribution") == 0) {
						spec.Address_Distribution = ParseAddressDistribution(spec.Producer_Id, field->value());
					} else if (strcmp(field->name(), "Request_Size_Distribution") == 0) {
						spec.Request_Size_Distribution = ParseSizeDistribution(spec.Producer_Id, field->value());
					} else if (strcmp(field->name(), "Average_Request_Size") == 0) {
						spec.Average_Request_Size = IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Average_Request_Size", field->value());
					} else if (strcmp(field->name(), "Variance_Request_Size") == 0) {
						spec.Variance_Request_Size = IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Variance_Request_Size", field->value());
					} else if (strcmp(field->name(), "Generated_Aligned_Addresses") == 0) {
						spec.Generated_Aligned_Addresses = ParseBool(spec.Producer_Id,
							"Generated_Aligned_Addresses", field->value());
					} else if (strcmp(field->name(), "Address_Alignment_Unit") == 0) {
						spec.Address_Alignment_Unit = IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Address_Alignment_Unit", field->value());
					} else if (strcmp(field->name(), "Address_Seed") == 0) {
						spec.Address_Seed = (int)IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Address_Seed", field->value());
					} else if (strcmp(field->name(), "Size_Seed") == 0) {
						spec.Size_Seed = (int)IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Size_Seed", field->value());
					} else if (strcmp(field->name(), "Request_Quota") == 0) {
						spec.Request_Quota = IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Request_Quota", field->value());
						have_quota = true;
					} else if (strcmp(field->name(), "FDP_Reclaim_Group_Identifier") == 0) {
						spec.FDP_Reclaim_Group_Identifier = (uint16_t)IOFlowParameterSetSynthetic::ParseUnsigned32(
							"FDP_Reclaim_Group_Identifier", field->value());
					} else if (strcmp(field->name(), "FDP_Placement_Handle") == 0) {
						std::string handle_val = field->value();
						std::string handle_val_upper = handle_val;
						std::transform(handle_val_upper.begin(), handle_val_upper.end(), handle_val_upper.begin(), ::toupper);
						if (handle_val_upper == "NONE") {
							// The explicit, backward-compatible absent-hint syntax: an
							// omitted <FDP_Placement_Handle> element still defaults to 0
							// (MultiProducerSpec's own in-class initializer, untouched),
							// not this sentinel -- "no hint" must be requested, never
							// inferred from silence.
							spec.FDP_Placement_Handle = FDPPlacementIdentifierType::INVALID_VALUE;
							have_none_handle = true;
						} else {
							spec.FDP_Placement_Handle = (uint16_t)IOFlowParameterSetSynthetic::ParseUnsigned32(
								"FDP_Placement_Handle", field->value());
						}
					} else if (strcmp(field->name(), "Phase") == 0) {
						spec.Phase = IOFlowParameterSetSynthetic::ParseUnsigned32(
							"Phase", field->value());
					}
				}
				if (!have_id) {
					PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: a <Producer> is missing "
						"<Producer_Id>. Every producer needs a stable diagnostic label.")
				}
				if (!have_length || spec.LBA_Range_Length_Sectors == 0) {
					PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: producer '" << spec.Producer_Id
						<< "' has no, or a zero, <LBA_Range_Length_Sectors>. Every producer needs a "
						"nonzero logical-address range.")
				}
				if (!have_quota || spec.Request_Quota == 0) {
					PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: producer '" << spec.Producer_Id
						<< "' has no, or a zero, <Request_Quota>. Stage A's scheduling contract requires "
						"an EXACT, nonzero request-count budget per producer -- there is no probabilistic "
						"fallback and no silent renormalization.")
				}
				if (have_none_handle) {
					// The complete-absent-hint-pair contract is enforced here,
					// independent of field order in the XML and independent of
					// whatever <FDP_Reclaim_Group_Identifier> may ALSO have been
					// written in this <Producer> block: requesting no placement
					// handle means no placement intent at all, so the reclaim
					// group is forced to the same sentinel unconditionally. A
					// producer cannot express "no RUH, but reclaim group 3."
					spec.FDP_Reclaim_Group_Identifier = FDPPlacementIdentifierType::INVALID_VALUE;
				}
				Producers.push_back(spec);
			}
		}
	} catch (...) {
		PRINT_ERROR("Error in IO_Flow_Parameter_Set_MultiProducer_Synthetic!")
	}

	/* Total_Requests_To_Generate is DERIVED, not parsed -- see the field's own
	 * comment in the header for why this is what "reject inconsistent producer
	 * quotas instead of silently renormalizing them" means here: there is no
	 * second, independently-configured total for the quotas to disagree with. */
	if (Producers.empty()) {
		PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: no <Producer> elements were found. "
			"A multi-producer flow needs at least one producer.")
	}
	uint64_t total = 0;
	for (auto const& p : Producers) {
		total += p.Request_Quota;
	}
	if (total == 0 || total > 0xFFFFFFFFull) {
		PRINT_ERROR("IO_Flow_Parameter_Set_MultiProducer_Synthetic: the sum of every producer's "
			"Request_Quota is " << total << ", which is zero or does not fit in the 32-bit request "
			"count this simulator uses everywhere else.")
	}
	Total_Requests_To_Generate = (unsigned int)total;
}
