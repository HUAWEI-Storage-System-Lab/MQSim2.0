#include "IOFlowParameterSetKvGen.h"
#include <cstring>
#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>

namespace {
/* A multiplier onto seconds, so zero or negative is not a scale at all. */
double ParseTimeScale(const std::string& text)
{
	const double parsed = IOFlowParameterSet::ParseFiniteDouble("Time_Scale", text);
	if (parsed <= 0.0) {
		throw std::out_of_range("Time_Scale: must be greater than zero: \"" + text + "\"");
	}
	return parsed;
}
}

void IOFlowParameterSetKvGen::SerializeToXml(Utils::XmlWriter& xmlwriter)
{
	xmlwriter.WriteOpenTag("IO_Flow_Parameter_Set_KvGen");
	IOFlowParameterSet::SerializeToXml(xmlwriter);
	xmlwriter.WriteAttributeString("Trace", Trace);
	xmlwriter.WriteAttributeString("Block_Tokens", std::to_string(Block_Tokens));
	xmlwriter.WriteAttributeString("Max_Concurrent_Requests",
		std::to_string(Max_Concurrent_Requests));
	/* A5.4-5 provenance: what the run actually used to convert trace timestamps.
	 * Recorded here, in the configuration record, rather than in the result document,
	 * whose hash is a frozen characterization artifact. */
	xmlwriter.WriteAttributeString("Trace_Time_Unit",
		Trace_Time_Unit.empty() ? std::string("(unset)") : Trace_Time_Unit);
	xmlwriter.WriteAttributeString("Effective_Time_Scale", std::to_string(Time_Scale));
	xmlwriter.WriteCloseTag();
}

/* The elements THIS set owns.  Previously the guard was an allow-list of base names that
 * also carried every Synthetic, TraceBased and ZNS field -- Seed, Read_Percentage,
 * Stop_Time, Zone_Slba and some two dozen more.  None of them is parsed for a KvGen flow
 * (only the Synthetic/ZNS/TraceBased sets read them, and those parsers never run here), so
 * writing one into a KvGen workload changed nothing while reading as a configured
 * experiment.  Validation is now this list plus IOFlowParameterSet::SharedFlowElements(),
 * which is what the base parser and the stream set actually consume. */
static const std::set<std::string>& kvGenOwnElements()
{
	static const std::set<std::string> own = {
		"Trace", "Trace_Format", "Trace_Time_Unit", "Arrival_Model", "Block_Tokens",
		"Time_Scale", "Limit", "Model", "Bytes_Per_Token", "Retain_GB", "Eviction",
		"Alloc_Granularity", "Max_IO_Sectors", "Fs_Model", "Gpu_Tier_Tokens", "Trim_On_Evict",
		"Dispatch_Put_us", "Unlink_Overhead_us", "Unlink_mbps", "Read_Svc_Overhead_us",
		"Read_Svc_Bandwidth_mbps", "IO_Threads", "Max_Concurrent_Requests",
		"Saturate_Admission", "Prefill_Fixed_ms", "Prefill_Tok_Per_s", "Tpot_ms",
		"Decode_Start_ms", "Immediate_Visibility", "Save_Decode_Cache", "Gpu_Sched",
		"Sched_Token_Budget", "Gpu_KV_Tokens", "Sched_Pipeline_Steps", "Sched_Block_Tokens",
		"Sched_Prefill_Tok_Per_s", "Decode_Base_ms", "Decode_ms_Per_1k",
		"Connector_ms_Per_Chunk", "Latency_Out", "Max_Output_Tokens", "Force_Output_Tokens",
	};
	return own;
}

void IOFlowParameterSetKvGen::DeserializeFromXml(rapidxml::xml_node<>* node)
{
	IOFlowParameterSet::DeserializeFromXml(node);
	try {
	/* An element this set does not know is REFUSED, not skipped. Retain_GB, Eviction and
	 * Fs_Model were parsed and never read for three days; a misspelt element is the same
	 * failure one level up -- the header default applies and nothing says so. */
	RequireKnownElements(node, "IO_Flow_Parameter_Set_KvGen", kvGenOwnElements());
	RequireDefaultFdpFields(node, "IO_Flow_Parameter_Set_KvGen");
	for (auto p = node->first_node(); p; p = p->next_sibling()) {
		const char* n = p->name();
		const std::string v = p->value() ? p->value() : "";
		if      (strcmp(n, "Trace") == 0)                 Trace = v;
		else if (strcmp(n, "Trace_Format") == 0)          Trace_Format = v;
		else if (strcmp(n, "Block_Tokens") == 0)          Block_Tokens = IOFlowParameterSetSynthetic::ParseUnsigned32("Block_Tokens", v);
		else if (strcmp(n, "Time_Scale") == 0)            { Time_Scale = ParseTimeScale(v); Time_Scale_Explicit = true; }
		else if (strcmp(n, "Limit") == 0)                 Limit = (unsigned long)IOFlowParameterSetSynthetic::ParseUnsigned64("Limit", v);
		else if (strcmp(n, "Model") == 0)                 Model = v;
		else if (strcmp(n, "Bytes_Per_Token") == 0)       Bytes_Per_Token = (unsigned long)IOFlowParameterSetSynthetic::ParseUnsigned64("Bytes_Per_Token", v);
		else if (strcmp(n, "Retain_GB") == 0)             Retain_GB = ParseNonNegativeDouble("Retain_GB", v);
		else if (strcmp(n, "Eviction") == 0)              Eviction = v;
		else if (strcmp(n, "Alloc_Granularity") == 0)     Alloc_Granularity = IOFlowParameterSetSynthetic::ParseUnsigned32("Alloc_Granularity", v);
		else if (strcmp(n, "Max_IO_Sectors") == 0)        Max_IO_Sectors = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_IO_Sectors", v);
		else if (strcmp(n, "Fs_Model") == 0)              Fs_Model = v;
		else if (strcmp(n, "Gpu_Tier_Tokens") == 0)       Gpu_Tier_Tokens = (unsigned long)IOFlowParameterSetSynthetic::ParseUnsigned64("Gpu_Tier_Tokens", v);
		else if (strcmp(n, "Trim_On_Evict") == 0)         Trim_On_Evict = ParseBoolean("Trim_On_Evict", v);
		else if (strcmp(n, "Dispatch_Put_us") == 0)        Dispatch_Put_us = ParseNonNegativeDouble("Dispatch_Put_us", v);
		else if (strcmp(n, "Unlink_Overhead_us") == 0)     Unlink_Overhead_us = ParseNonNegativeDouble("Unlink_Overhead_us", v);
		else if (strcmp(n, "Unlink_mbps") == 0)            Unlink_mbps = ParseNonNegativeDouble("Unlink_mbps", v);
		else if (strcmp(n, "Read_Svc_Overhead_us") == 0)   Read_Svc_Overhead_us = ParseNonNegativeDouble("Read_Svc_Overhead_us", v);
		else if (strcmp(n, "Read_Svc_Bandwidth_mbps") == 0)
			Read_Svc_Bandwidth_mbps = ParseNonNegativeDouble("Read_Svc_Bandwidth_mbps", v);
		else if (strcmp(n, "IO_Threads") == 0)             IO_Threads = IOFlowParameterSetSynthetic::ParseUnsigned32("IO_Threads", v);
		else if (strcmp(n, "Max_Concurrent_Requests") == 0)
			Max_Concurrent_Requests = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_Concurrent_Requests", v);
		else if (strcmp(n, "Saturate_Admission") == 0)
			Saturate_Admission = ParseBoolean("Saturate_Admission", v);
		else if (strcmp(n, "Prefill_Fixed_ms") == 0)      Prefill_Fixed_ms = ParseNonNegativeDouble("Prefill_Fixed_ms", v);
		else if (strcmp(n, "Prefill_Tok_Per_s") == 0)     Prefill_Tok_Per_s = ParseNonNegativeDouble("Prefill_Tok_Per_s", v);
		else if (strcmp(n, "Tpot_ms") == 0)               Tpot_ms = ParseNonNegativeDouble("Tpot_ms", v);
		else if (strcmp(n, "Decode_Start_ms") == 0)       Decode_Start_ms = ParseNonNegativeDouble("Decode_Start_ms", v);
		else if (strcmp(n, "Immediate_Visibility") == 0)
			Immediate_Visibility = ParseBoolean("Immediate_Visibility", v);
		else if (strcmp(n, "Save_Decode_Cache") == 0)
			Save_Decode_Cache = ParseBoolean("Save_Decode_Cache", v);
		else if (strcmp(n, "Gpu_Sched") == 0)
			Gpu_Sched = ParseBoolean("Gpu_Sched", v);
		else if (strcmp(n, "Sched_Token_Budget") == 0)    Sched_Token_Budget = IOFlowParameterSetSynthetic::ParseUnsigned32("Sched_Token_Budget", v);
		else if (strcmp(n, "Gpu_KV_Tokens") == 0)         Gpu_KV_Tokens = (unsigned long)IOFlowParameterSetSynthetic::ParseUnsigned64("Gpu_KV_Tokens", v);
		else if (strcmp(n, "Sched_Pipeline_Steps") == 0)  Sched_Pipeline_Steps = IOFlowParameterSetSynthetic::ParseUnsigned32("Sched_Pipeline_Steps", v);
		else if (strcmp(n, "Sched_Block_Tokens") == 0)    Sched_Block_Tokens = IOFlowParameterSetSynthetic::ParseUnsigned32("Sched_Block_Tokens", v);
		else if (strcmp(n, "Sched_Prefill_Tok_Per_s") == 0)
			Sched_Prefill_Tok_Per_s = ParseNonNegativeDouble("Sched_Prefill_Tok_Per_s", v);
		else if (strcmp(n, "Decode_Base_ms") == 0)        Decode_Base_ms = ParseNonNegativeDouble("Decode_Base_ms", v);
		else if (strcmp(n, "Decode_ms_Per_1k") == 0)      Decode_ms_Per_1k = ParseNonNegativeDouble("Decode_ms_Per_1k", v);
		else if (strcmp(n, "Connector_ms_Per_Chunk") == 0)
			Connector_ms_Per_Chunk = ParseNonNegativeDouble("Connector_ms_Per_Chunk", v);
		else if (strcmp(n, "Latency_Out") == 0)           Latency_Out = v;
		else if (strcmp(n, "Max_Output_Tokens") == 0)     Max_Output_Tokens = IOFlowParameterSetSynthetic::ParseUnsigned32("Max_Output_Tokens", v);
		else if (strcmp(n, "Force_Output_Tokens") == 0)   Force_Output_Tokens = IOFlowParameterSetSynthetic::ParseUnsigned32("Force_Output_Tokens", v);
		else if (strcmp(n, "Trace_Time_Unit") == 0)      Trace_Time_Unit = v;
		else if (strcmp(n, "Arrival_Model") == 0)        Arrival_Model = v;

	}
	} catch (const std::exception& error) {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: " << error.what())
	}
	/* A5.4-6.  Only AS_RECORDED is implemented.  The library's binned arrival models are
	 * unreachable from here, so naming one is refused rather than silently replaced by the
	 * schedule the trace already carries.  No new replay scheduling is introduced, and the
	 * order in which requests are issued is unchanged. */
	if (!Arrival_Model.empty()) {
		std::string want = Arrival_Model;
		std::transform(want.begin(), want.end(), want.begin(), ::toupper);
		if (want != "AS_RECORDED") {
			PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Arrival_Model> '" << Arrival_Model
				<< "' is not supported. This flow replays the trace's own arrival times, so "
				   "AS_RECORDED is the only accepted value; omit the element to get it.")
		}
	}

	/* A5.4-5.  Resolve the trace's time unit into the multiplier the loader already uses
	 * (arrival_ns = raw_timestamp * Time_Scale * 1e9).  Stating it both ways is ambiguous
	 * and is refused; stating it neither way keeps the historical Time_Scale default. */
	if (!Trace_Time_Unit.empty()) {
		if (Time_Scale_Explicit) {
			PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Trace_Time_Unit> and <Time_Scale> both "
				"state how a trace timestamp becomes simulated time. Supply exactly one.")
		}
		std::string unit = Trace_Time_Unit;
		std::transform(unit.begin(), unit.end(), unit.begin(), ::tolower);
		if      (unit == "ns") Time_Scale = 1e-9;
		else if (unit == "us") Time_Scale = 1e-6;
		else if (unit == "ms") Time_Scale = 1e-3;
		else {
			PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Trace_Time_Unit> '" << Trace_Time_Unit
				<< "' is not one of ns, us, ms. Seconds are expressed with <Time_Scale>1.0.")
		}
	}

	if (Trace.empty()) {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen needs a <Trace> path")
	}
	/* The scheduler IS the residency model, and it is a batch model: with no width there
	 * is no batch and the request would hold a slot that does not exist. Refusing here
	 * beats running and reporting a concurrency-1 answer under a batch heading. */
	if (Gpu_Sched && Max_Concurrent_Requests == 0) {
		PRINT_ERROR("IO_Flow_Parameter_Set_KvGen: <Gpu_Sched> needs <Max_Concurrent_Requests>")
	}
}
