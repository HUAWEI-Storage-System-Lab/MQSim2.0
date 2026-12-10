// Focused linked test: a synthetic flow parameter must be parsed at the width
// its destination actually has, and a value that does not fit must be rejected
// by name rather than swallowed.
//
// Bandwidth is bytes per second, so an ordinary link rate is a large number:
// 8 Gb/s is 8,000,000,000 here.  The field was parsed with std::stoi into an
// `unsigned int`, and 8e9 exceeds both INT_MAX and UINT_MAX.  std::stoi threw
// std::out_of_range, the surrounding try block caught everything with
// `catch (...)`, and the whole flow definition was reported as a single generic
// "Error in IO_Flow_Parameter_Set_Synthetic!" before the process exited.  The
// twenty canonical throughput workloads all carry that Bandwidth value, so none
// of them could run at all, and the message never said which parameter was at
// fault.
//
// This test drives the production parser, IOFlowParameterSetSynthetic::
// DeserializeFromXml, on rapidxml documents built here, and checks three things:
// the canonical value is accepted exactly, ordinary legacy values are unchanged,
// and malformed, negative and genuinely-too-large values are rejected with a
// message naming the parameter.
//
// Acceptance is checked through the whole parser, on documents built here.
// Rejection is checked on the checked conversions themselves, because the
// parser's handler ends in PRINT_ERROR, which blocks on stdin and then exits the
// process: an error that reached it could not be reported by a test at all.
// That is why the conversions are named members rather than file-local helpers.

#include <iostream>
#include <string>
#include <vector>

#include "IOFlowParameterSet.h"
#include "../utils/rapidxml/rapidxml.hpp"

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER IOFlowParameterSetSynthetic::DeserializeFromXml bandwidth_width";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// The canonical throughput workloads emit exactly this, from
// generate_workloads.py: IOPS_BANDWIDTH = 8_000_000_000.
const uint64_t kCanonicalBandwidth = 8000000000ULL;

// Parses one synthetic flow definition and hands back the populated parameter
// set.  The document is owned here because rapidxml keeps pointers into the
// buffer it parsed.
struct ParsedFlow
{
	std::vector<char> buffer;
	rapidxml::xml_document<> document;
	IOFlowParameterSetSynthetic parameters;

	explicit ParsedFlow(const std::string& xml)
	{
		buffer.assign(xml.begin(), xml.end());
		buffer.push_back('\0');
		document.parse<0>(buffer.data());
		parameters.DeserializeFromXml(document.first_node());
	}
};

std::string flowXml(const std::string& bandwidth,
                    const std::string& queue_depth = "32",
                    const std::string& request_size = "8")
{
	return
		"<IO_Flow_Parameter_Set_Synthetic>"
		"<Priority_Class>HIGH</Priority_Class>"
		"<Working_Set_Percentage>100</Working_Set_Percentage>"
		"<Synthetic_Generator_Type>BANDWIDTH</Synthetic_Generator_Type>"
		"<Read_Percentage>100</Read_Percentage>"
		"<Address_Distribution>RANDOM_UNIFORM</Address_Distribution>"
		"<Percentage_of_Hot_Region>0</Percentage_of_Hot_Region>"
		"<Generated_Aligned_Addresses>true</Generated_Aligned_Addresses>"
		"<Address_Alignment_Unit>8</Address_Alignment_Unit>"
		"<Request_Size_Distribution>FIXED</Request_Size_Distribution>"
		"<Average_Request_Size>" + request_size + "</Average_Request_Size>"
		"<Variance_Request_Size>0</Variance_Request_Size>"
		"<Seed>1234</Seed>"
		"<Average_No_of_Reqs_in_Queue>" + queue_depth + "</Average_No_of_Reqs_in_Queue>"
		"<Bandwidth>" + bandwidth + "</Bandwidth>"
		"<Stop_Time>3000000000</Stop_Time>"
		"<Total_Requests_To_Generate>0</Total_Requests_To_Generate>"
		"</IO_Flow_Parameter_Set_Synthetic>";
}

// True when the checked conversion rejected the text, which is what lets the
// caller report the offending parameter instead of the whole flow definition.
bool rejected64(const std::string& text, std::string& message)
{
	try {
		(void)IOFlowParameterSetSynthetic::ParseUnsigned64("Bandwidth", text);
		return false;
	} catch (const std::exception& error) {
		message = error.what();
		return true;
	}
}

bool rejected32(const char* parameter, const std::string& text, std::string& message)
{
	try {
		(void)IOFlowParameterSetSynthetic::ParseUnsigned32(parameter, text);
		return false;
	} catch (const std::exception& error) {
		message = error.what();
		return true;
	}
}

bool mentions(const std::string& haystack, const std::string& needle)
{
	return haystack.find(needle) != std::string::npos;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// The canonical value is accepted, exactly, with no truncation or wrap.
	{
		ParsedFlow parsed(flowXml("8000000000"));
		check((uint64_t)parsed.parameters.Bandwidth == kCanonicalBandwidth,
		      "the canonical 8,000,000,000 byte/s bandwidth is parsed exactly");
		check(parsed.parameters.Average_No_of_Reqs_in_Queue == 32,
		      "the queue depth alongside it is still parsed");
		check(parsed.parameters.Average_Request_Size == 8,
		      "the request size alongside it is still parsed");
	}

	// Ordinary legacy values are unchanged, including zero, which means
	// "unlimited" to the flow.
	{
		const char* const legacy[] = { "0", "1", "4096", "1000000", "2147483647", "4294967295" };
		for (const char* value : legacy) {
			ParsedFlow parsed(flowXml(value));
			check((uint64_t)parsed.parameters.Bandwidth == std::stoull(value),
			      std::string("legacy bandwidth ") + value + " is unchanged");
		}
	}

	// The conversion accepts the canonical value directly too, and returns it
	// unchanged.
	check(IOFlowParameterSetSynthetic::ParseUnsigned64("Bandwidth", "8000000000")
	      == kCanonicalBandwidth,
	      "the checked conversion returns 8,000,000,000 unchanged");

	// A value beyond 64 bits is a genuine overflow and must be rejected, by name.
	{
		std::string message;
		check(rejected64("99999999999999999999999", message),
		      "a bandwidth beyond 64 bits is rejected");
		check(mentions(message, "Bandwidth"),
		      "the overflow message names the parameter: " + message);
	}

	// A negative value must be rejected rather than wrapping to a huge positive
	// one, which is what an unsigned conversion does with a leading minus.
	{
		std::string message;
		check(rejected64("-1", message), "a negative bandwidth is rejected");
		check(mentions(message, "Bandwidth"),
		      "the negative-value message names the parameter: " + message);
		check(mentions(message, "negative"),
		      "the negative-value message says the value was negative: " + message);
	}

	// Malformed text must be rejected, not silently truncated to a prefix.
	{
		std::string message;
		check(rejected64("eight billion", message), "a non-numeric bandwidth is rejected");
		check(mentions(message, "Bandwidth"),
		      "the malformed-value message names the parameter: " + message);
		std::string trailing;
		check(rejected64("8000000000x", trailing),
		      "a bandwidth with trailing characters is rejected");
		check(mentions(trailing, "trailing"),
		      "the trailing-character message says so: " + trailing);
	}

	// A parameter whose destination really is 32 bits still rejects a value that
	// does not fit it, so widening Bandwidth did not widen everything.
	{
		std::string message;
		check(rejected32("Average_No_of_Reqs_in_Queue", "8000000000", message),
		      "a queue depth that exceeds 32 bits is rejected");
		check(mentions(message, "Average_No_of_Reqs_in_Queue"),
		      "the 32-bit overflow message names that parameter: " + message);
		std::string ok;
		check(!rejected32("Average_No_of_Reqs_in_Queue", "4294967295", ok),
		      "the largest value a 32-bit parameter can hold is still accepted");
	}

	std::cout << "  canonical_bandwidth=" << kCanonicalBandwidth << " parsed_exactly=yes" << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
