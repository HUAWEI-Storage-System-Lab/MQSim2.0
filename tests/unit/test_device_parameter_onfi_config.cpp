// The ONFI 5.0/6.0 public configuration contract round-trips through
// DeviceParameterSet's real parser and serializer (M1.2c).
//
// WHAT THIS PINS, and why it is a separate file from
// test_device_parameter_key_roundtrip.cpp (which predates ONFI support and is
// about a single misspelled key, not this contract).
//
// A. A document that never mentions Flash_Comm_Protocol=NVLPDDR4 or any ONFI_*
//    element serializes with NEITHER -- not even Flash_Comm_Protocol's own
//    value changing from "NVDDR2". This is the in-process half of the
//    byte-identical-legacy-provenance guarantee; tests/storage/
//    test_onfi_public_config.py (case A) is the end-to-end half, driving the
//    real binary and checking the result document's
//    Physical_Configuration_Provenance element.
// B. Flash_Comm_Protocol=NVLPDDR4 with ONFI_Revision/ONFI_Protocol_Mode/
//    ONFI_Timing_Mode serializes all four values back out, verbatim.
// C. An ONFI_Override_* value serializes and round-trips (parse -> serialize
//    -> parse again recovers the same overridden value, not the compiled
//    default) -- the lossless-round-trip property
//    test_device_parameter_key_roundtrip.cpp's case F already pins for the
//    suspension keys, extended to this contract.
// D. Flash_Comm_Protocol only accepts its two recognized spellings; anything
//    else throws via PRINT_ERROR (an uncatchable std::exit(1) exists for a
//    production run, but this harness wraps parse() so a prior test already
//    established -- see test_device_parameter_key_roundtrip.cpp -- that the
//    parser's own malformed-document path is exercised; the explicit-
//    rejection diagnostics for invalid ONFI COMBINATIONS, which go through
//    DeviceParameterSet::ValidateAndAbortOnError, call std::exit(1) directly
//    and are NOT testable in-process. They are covered end-to-end instead by
//    tests/storage/test_onfi_public_config.py (case E), which drives the real
//    built binary and inspects its exit code and diagnostic text.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <unistd.h>

#include "DeviceParameterSet.h"
#include "ONFITimingProfiles.h"
#include "XMLWriter.h"
#include "rapidxml/rapidxml.hpp"

using SSD_Components::ONFI_Protocol;
using SSD_Components::ONFI_Revision;
using SSD_Components::ONFI_Protocol_Mode;
using SSD_Components::ONFITimingParam;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER DeviceParameterSet::SerializeToXml "
	"onfi_public_config_round_trips_and_stays_legacy_silent";

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) {
		++failures;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
	}
}

// Resets every field this file touches to its compiled default, so cases are
// independent regardless of execution order.
void resetOnfiFields()
{
	DeviceParameterSet::Flash_Comm_Protocol = ONFI_Protocol::NVDDR2;
	DeviceParameterSet::Onfi_Revision = ONFI_Revision::LEGACY;
	DeviceParameterSet::Onfi_Protocol_Mode = ONFI_Protocol_Mode::CONVENTIONAL;
	DeviceParameterSet::Onfi_Protocol_Mode_Seen = false;
	DeviceParameterSet::Onfi_Timing_Mode = 0;
	DeviceParameterSet::Onfi_Timing_Mode_Seen = false;
	DeviceParameterSet::Onfi_Overrides = SSD_Components::ONFITimingOverrides();
	DeviceParameterSet::Channel_Transfer_Rate_Seen = false;
	// M1.4d.  Reset to "not stated" (0 / not-seen), the same pre-resolution
	// state ValidateAndAbortOnError would see -- this file never calls that
	// function (see comment D below), so these fields stay exactly what
	// DeserializeFromXml last left them, unlike a real run where they would
	// already be resolved to 2/3 by validation before anything reads them.
	DeviceParameterSet::Onfi_Column_Address_Cycles = 0;
	DeviceParameterSet::Onfi_Column_Address_Cycles_Seen = false;
	DeviceParameterSet::Onfi_Row_Address_Cycles = 0;
	DeviceParameterSet::Onfi_Row_Address_Cycles_Seen = false;
}

bool parse(const std::string& xml)
{
	std::vector<char> buffer(xml.begin(), xml.end());
	buffer.push_back('\0');
	rapidxml::xml_document<> doc;
	doc.parse<0>(&buffer[0]);
	rapidxml::xml_node<>* node = doc.first_node("Device_Parameter_Set");
	if (node == nullptr) { return false; }
	DeviceParameterSet parameters;
	parameters.DeserializeFromXml(node);
	return true;
}

std::string document(const std::string& body)
{
	return "<Device_Parameter_Set>\n" + body + "</Device_Parameter_Set>\n";
}

std::string scratchPath(const char* stem)
{
	const char* tmp = std::getenv("TMPDIR");
	std::string dir = (tmp != nullptr && tmp[0] != '\0') ? tmp : "/tmp";
	if (!dir.empty() && dir.back() != '/') { dir += '/'; }
	return dir + "mqsim_onfi_config_" + stem + "_" + std::to_string((long)getpid()) + ".xml";
}

std::string serialize(const char* stem)
{
	const std::string path = scratchPath(stem);
	{
		Utils::XmlWriter writer;
		writer.Open(path.c_str());
		DeviceParameterSet parameters;
		parameters.SerializeToXml(writer);
		writer.Close();
	}
	std::ifstream in(path.c_str());
	const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	std::remove(path.c_str());
	return text;
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A. Legacy stays silent: no ONFI_* attribute, Flash_Comm_Protocol
	//         unchanged from "NVDDR2". ------------------------------------
	{
		resetOnfiFields();
		parse(document(""));
		const std::string emitted = serialize("legacy");
		check(emitted.find("Flash_Comm_Protocol") != std::string::npos
			&& emitted.find("NVDDR2") != std::string::npos,
			"A: an empty document still serializes Flash_Comm_Protocol=NVDDR2 (the "
			"pre-existing default, untouched)");
		check(emitted.find("ONFI_Revision") == std::string::npos,
			"A: and emits no ONFI_Revision attribute at all");
		check(emitted.find("ONFI_Protocol_Mode") == std::string::npos,
			"A: no ONFI_Protocol_Mode");
		check(emitted.find("ONFI_Timing_Mode") == std::string::npos,
			"A: no ONFI_Timing_Mode");
		check(emitted.find("ONFI_Override_") == std::string::npos,
			"A: no ONFI_Override_* attribute");
		check(emitted.find("ONFI_Column_Address_Cycles") == std::string::npos,
			"A: no ONFI_Column_Address_Cycles attribute (M1.4d)");
		check(emitted.find("ONFI_Row_Address_Cycles") == std::string::npos,
			"A: no ONFI_Row_Address_Cycles attribute (M1.4d)");
	}

	// ---- B. NVLPDDR4 + ONFI_6_0 + mode 21 serializes all four back out. --
	{
		resetOnfiFields();
		parse(document(
			"\t<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n"
			"\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
			"\t<ONFI_Protocol_Mode>CONVENTIONAL</ONFI_Protocol_Mode>\n"
			"\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"));
		check(DeviceParameterSet::Flash_Comm_Protocol == ONFI_Protocol::NVLPDDR4,
			"B: the parser resolves Flash_Comm_Protocol=NVLPDDR4");
		check(DeviceParameterSet::Onfi_Revision == ONFI_Revision::ONFI_6_0,
			"B: ...and ONFI_Revision=ONFI_6_0");
		check(DeviceParameterSet::Onfi_Timing_Mode == 21 && DeviceParameterSet::Onfi_Timing_Mode_Seen,
			"B: ...and ONFI_Timing_Mode=21, marked as explicitly stated");

		const std::string emitted = serialize("nvlpddr4");
		check(emitted.find("NVLPDDR4") != std::string::npos,
			"B: the serializer emits Flash_Comm_Protocol=NVLPDDR4");
		check(emitted.find("ONFI_Revision") != std::string::npos
			&& emitted.find("ONFI_6_0") != std::string::npos,
			"B: ...and ONFI_Revision=ONFI_6_0");
		check(emitted.find("ONFI_Timing_Mode") != std::string::npos
			&& emitted.find(">21<") != std::string::npos,
			"B: ...and ONFI_Timing_Mode=21");

		// Round trip: reparsing the emitted document recovers the same state.
		resetOnfiFields();
		parse(emitted);
		check(DeviceParameterSet::Flash_Comm_Protocol == ONFI_Protocol::NVLPDDR4
			&& DeviceParameterSet::Onfi_Revision == ONFI_Revision::ONFI_6_0
			&& DeviceParameterSet::Onfi_Timing_Mode == 21,
			"B: re-parsing MQSim's own serialized output recovers the identical "
			"configuration -- the round trip is lossless");
	}

	// ---- C. An override round-trips, not just the named fields. ----------
	{
		resetOnfiFields();
		parse(document(
			"\t<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n"
			"\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
			"\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
			"\t<ONFI_Override_t_ADL>999</ONFI_Override_t_ADL>\n"));
		check(DeviceParameterSet::Onfi_Overrides.Present[(int)ONFITimingParam::t_ADL]
			&& DeviceParameterSet::Onfi_Overrides.Value[(int)ONFITimingParam::t_ADL] == 999.0,
			"C: ONFI_Override_t_ADL is parsed and marked present");

		const std::string emitted = serialize("override");
		check(emitted.find("ONFI_Override_t_ADL") != std::string::npos
			&& emitted.find("999") != std::string::npos,
			"C: the override is serialized back out");

		resetOnfiFields();
		parse(emitted);
		check(DeviceParameterSet::Onfi_Overrides.Present[(int)ONFITimingParam::t_ADL]
			&& DeviceParameterSet::Onfi_Overrides.Value[(int)ONFITimingParam::t_ADL] == 999.0,
			"C: re-parsing recovers the overridden value, not the compiled default -- "
			"an override is not silently dropped on a round trip");
	}

	// ---- E. ONFI_Column_Address_Cycles/ONFI_Row_Address_Cycles round-trip,
	//         explicit values, and are marked _Seen (M1.4d). Geometry/range
	//         validation and NVDDR2 rejection go through
	//         DeviceParameterSet::ValidateAndAbortOnError, which calls
	//         std::exit(1) on failure and is therefore NOT testable
	//         in-process -- same reasoning as case D's own note; those are
	//         covered end-to-end by tests/storage/test_onfi_public_config.py. ---
	{
		resetOnfiFields();
		parse(document(
			"\t<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n"
			"\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
			"\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"
			"\t<ONFI_Column_Address_Cycles>2</ONFI_Column_Address_Cycles>\n"
			"\t<ONFI_Row_Address_Cycles>3</ONFI_Row_Address_Cycles>\n"));
		check(DeviceParameterSet::Onfi_Column_Address_Cycles == 2
			&& DeviceParameterSet::Onfi_Column_Address_Cycles_Seen,
			"E: ONFI_Column_Address_Cycles is parsed and marked explicitly stated");
		check(DeviceParameterSet::Onfi_Row_Address_Cycles == 3
			&& DeviceParameterSet::Onfi_Row_Address_Cycles_Seen,
			"E: ONFI_Row_Address_Cycles is parsed and marked explicitly stated");

		const std::string emitted = serialize("address_cycles");
		check(emitted.find("ONFI_Column_Address_Cycles") != std::string::npos
			&& emitted.find(">2<") != std::string::npos,
			"E: ONFI_Column_Address_Cycles is serialized back out");
		check(emitted.find("ONFI_Row_Address_Cycles") != std::string::npos
			&& emitted.find(">3<") != std::string::npos,
			"E: ONFI_Row_Address_Cycles is serialized back out");

		resetOnfiFields();
		parse(emitted);
		check(DeviceParameterSet::Onfi_Column_Address_Cycles == 2
			&& DeviceParameterSet::Onfi_Column_Address_Cycles_Seen
			&& DeviceParameterSet::Onfi_Row_Address_Cycles == 3
			&& DeviceParameterSet::Onfi_Row_Address_Cycles_Seen,
			"E: re-parsing MQSim's own serialized output recovers the identical "
			"address-cycle configuration -- the round trip is lossless");
	}

	// ---- F. A document that never states the two fields leaves them
	//         unresolved (0 / not-seen) at the parser level -- resolution to
	//         the reference default (2, 3) is ValidateAndAbortOnError's job,
	//         not DeserializeFromXml's (M1.4d). ------------------------------
	{
		resetOnfiFields();
		parse(document(
			"\t<Flash_Comm_Protocol>NVLPDDR4</Flash_Comm_Protocol>\n"
			"\t<ONFI_Revision>ONFI_6_0</ONFI_Revision>\n"
			"\t<ONFI_Timing_Mode>21</ONFI_Timing_Mode>\n"));
		check(!DeviceParameterSet::Onfi_Column_Address_Cycles_Seen
			&& !DeviceParameterSet::Onfi_Row_Address_Cycles_Seen,
			"F: a document that never states either field leaves both unseen -- the parser "
			"itself does not silently default them to 2/3");
	}

	// ---- D. Flash_Comm_Protocol accepts exactly its two spellings. -------
	{
		resetOnfiFields();
		parse(document("\t<Flash_Comm_Protocol>nvddr2</Flash_Comm_Protocol>\n"));
		check(DeviceParameterSet::Flash_Comm_Protocol == ONFI_Protocol::NVDDR2,
			"D: Flash_Comm_Protocol is matched case-insensitively (existing behavior, "
			"unchanged) -- lowercase nvddr2");

		resetOnfiFields();
		parse(document("\t<Flash_Comm_Protocol>nvlpddr4</Flash_Comm_Protocol>\n"));
		check(DeviceParameterSet::Flash_Comm_Protocol == ONFI_Protocol::NVLPDDR4,
			"D: ...and lowercase nvlpddr4");
	}

	resetOnfiFields();
	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
