#include "IOFlowParameterSetMoe.h"
#include <cstring>
#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>
#include "../../sim/Sim_Defs.h"

namespace {
// HOT_COLD's hot share, so a fraction of one by definition.
double ParseHotFraction(const std::string& text)
{
	const double parsed = IOFlowParameterSet::ParseFiniteDouble("Hot_Fraction", text);
	if (parsed < 0.0 || parsed > 1.0) {
		throw std::out_of_range("Hot_Fraction: must be between 0 and 1 inclusive: \"" + text + "\"");
	}
	return parsed;
}
}

void IOFlowParameterSetMoe::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	xmlwriter.WriteOpenTag("IO_Flow_Parameter_Set_Moe");
	IOFlowParameterSet::SerializeToXml(xmlwriter);
	xmlwriter.WriteAttributeString("Trace", Trace);
	xmlwriter.WriteAttributeString("Model", Model);
	xmlwriter.WriteAttributeString("Gpu_Cache_Experts", std::to_string(Gpu_Cache_Experts));
	if (Seed_Seen) {
		xmlwriter.WriteAttributeString("Seed", std::to_string(Seed));
	}
	xmlwriter.WriteCloseTag();
}

void IOFlowParameterSetMoe::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	IOFlowParameterSet::DeserializeFromXml(node);
	/* The elements this set owns. Seed was deliberately absent and actively refused here
	 * (A5.4-4): at the time, this flow only ever placed experts by a deterministic map, so
	 * a Seed could not change what the run did, and accepting it silently would have read as
	 * "this run was seeded" when it was not. RANDOM placement (ExpertPlacement::Config,
	 * kvgen/moe/placement.h) changed that -- it is a real, reachable policy that does draw a
	 * random permutation -- so Seed is now accepted, same as every other RANDOM-only knob
	 * (Regions, Hot_Fraction) that this set already carries and quietly ignores under any
	 * other policy. */
	static const std::set<std::string> kOwn = {
		"Trace", "Model", "Limit", "Gpu_Cache_Experts", "Gpu_Cache_Per_Layer",
		"Host_Cache_Experts", "Gpu_Policy", "Max_IO_Sectors", "Alloc_Granularity",
		"Xfer_KiB", "Placement", "Store_Order", "Fs_Model", "Regions", "Hot_Fraction",
		"Ssd_Count", "Layer_Compute_us", "Host_Per_Expert_us", "Lookahead_Layers",
		"Max_Inflight_Experts", "Steps_Out", "Fetches_Out", "Seed",
	};
	try {
		/* A5.4-1.  Every other unrecognized element is refused too: <Lookahead> instead of
		 * <Lookahead_Layers> used to be skipped, leaving the default in force silently. */
		RequireKnownElements(node, "IO_Flow_Parameter_Set_Moe", kOwn);
		RequireDefaultFdpFields(node, "IO_Flow_Parameter_Set_Moe");

		for (auto p = node->first_node(); p; p = p->next_sibling()) {
			const char* n = p->name();
			const std::string v = p->value() ? p->value() : "";
			if      (strcmp(n, "Trace") == 0)                Trace = v;
			else if (strcmp(n, "Model") == 0)                Model = v;
			else if (strcmp(n, "Limit") == 0)                Limit = (unsigned long)IOFlowParameterSetSynthetic::ParseUnsigned64("Limit", v);
			else if (strcmp(n, "Gpu_Cache_Experts") == 0)    Gpu_Cache_Experts = IOFlowParameterSetSynthetic::ParseUnsigned32("Gpu_Cache_Experts", v);
			else if (strcmp(n, "Gpu_Cache_Per_Layer") == 0)  Gpu_Cache_Per_Layer = ParseBoolean("Gpu_Cache_Per_Layer", v);
			else if (strcmp(n, "Host_Cache_Experts") == 0)   Host_Cache_Experts = IOFlowParameterSetSynthetic::ParseUnsigned32("Host_Cache_Experts", v);
			else if (strcmp(n, "Gpu_Policy") == 0)           Gpu_Policy = v;
			else if (strcmp(n, "Max_IO_Sectors") == 0)       Max_IO_Sectors = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_IO_Sectors", v);
			else if (strcmp(n, "Alloc_Granularity") == 0)    Alloc_Granularity = IOFlowParameterSetSynthetic::ParseUnsigned32("Alloc_Granularity", v);
			else if (strcmp(n, "Xfer_KiB") == 0)             Xfer_KiB = IOFlowParameterSetSynthetic::ParseUnsigned32("Xfer_KiB", v);
			else if (strcmp(n, "Placement") == 0)            Placement = v;
			else if (strcmp(n, "Store_Order") == 0)          Store_Order = v;
			else if (strcmp(n, "Fs_Model") == 0)             Fs_Model = v;
			else if (strcmp(n, "Regions") == 0)              Regions = IOFlowParameterSetSynthetic::ParseUnsigned32("Regions", v);
			else if (strcmp(n, "Hot_Fraction") == 0)         Hot_Fraction = ParseHotFraction(v);
			else if (strcmp(n, "Ssd_Count") == 0)            Ssd_Count = IOFlowParameterSetSynthetic::ParseUnsigned32("Ssd_Count", v);
			else if (strcmp(n, "Layer_Compute_us") == 0)     Layer_Compute_us = ParseNonNegativeDouble("Layer_Compute_us", v);
			else if (strcmp(n, "Host_Per_Expert_us") == 0)   Host_Per_Expert_us = ParseNonNegativeDouble("Host_Per_Expert_us", v);
			else if (strcmp(n, "Lookahead_Layers") == 0)     Lookahead_Layers = IOFlowParameterSetSynthetic::ParseUnsigned32("Lookahead_Layers", v);
			else if (strcmp(n, "Max_Inflight_Experts") == 0) Max_Inflight_Experts = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_Inflight_Experts", v);
			else if (strcmp(n, "Steps_Out") == 0)            Steps_Out = v;
			else if (strcmp(n, "Fetches_Out") == 0)          Fetches_Out = v;
			else if (strcmp(n, "Seed") == 0)                 { Seed = std::stoi(v); Seed_Seen = true; }
		}

		/* A5.3 MOE-A2-01.  OPTIMAL is Belady: evict the resident whose NEXT use is
		 * furthest away.  It needs the future reference string, supplied through
		 * ExpertCache::SetFutureReferences -- which has no caller anywhere in src/.  With
		 * no future, occurrences_ is empty, nextUseAfter returns UINT64_MAX for every
		 * expert, rankOf returns 0 for all of them, and the victim falls out of the
		 * insertion-sequence tiebreak: the arm runs as FIFO while reporting itself as the
		 * ceiling.  The header already says that "must be an error rather than a quietly
		 * wrong ceiling"; this is that error.  Refused until genuine future-reference
		 * Belady replacement exists -- see docs: MANDATORY deferred work, not optional.
		 * FIFO and LRU are unaffected and remain selectable. */
		std::string policy = Gpu_Policy;
		std::transform(policy.begin(), policy.end(), policy.begin(), ::toupper);
		if (policy == "OPTIMAL") {
			throw std::invalid_argument("IO_Flow_Parameter_Set_Moe: <Gpu_Policy>OPTIMAL is not "
				"available. Belady replacement requires the future reference string, which "
				"nothing in this build supplies, so the policy would silently run as FIFO and "
				"report itself as the optimal ceiling. Use LRU, FIFO or LFU.");
		}
	} catch (const std::exception& error) {
		PRINT_ERROR("IO_Flow_Parameter_Set_Moe: " << error.what())
	}
}
