// MQSim parses back the suspension key it writes.
//
// N-56.  `DeviceParameterSet::Preferred_suspend_erase_time_for_read` is written
// by the serializer as `Preferred_suspend_erase_time_for_read`, is named that in
// the header, is documented under that name in the README, is spelled that way by
// both of its sibling suspension keys, and is spelled that way in all 65 tracked
// configurations.  The parser recognised only the misspelled
// `Prefered_suspend_erase_time_for_read`.
//
// So the canonical key was an unknown element -- and this parser's if/else chain
// has no trailing else, so an unrecognised element is dropped with no warning, no
// error and no throw.  The field kept its compiled default and nothing said so.
// MQSim writes a full default configuration whenever the named config file is
// absent (see read_configuration_parameters in main.cpp), which is how every
// shipped configuration came to carry a key MQSim could not read back.
//
// WHY NOTHING BROKE.  All 65 tracked configurations declare 700000 for this field,
// which is also its compiled default, so the value silently discarded was equal to
// the value retained.  That is luck, not design: editing any of them to a different
// number had no effect before this fix.
//
// THE ALIAS IS DELIBERATE AND ITS PRECEDENCE IS NOT THE LOOP'S ACCIDENT.  The
// misspelling stays accepted as an undocumented input alias, because an out-of-tree
// configuration may use it even though nothing here ever emitted it.  When both
// spellings appear, the CANONICAL one wins WHATEVER THE DOCUMENT ORDER -- cases C
// and D below must agree.  Two independent branches would instead let whichever
// element came last win, which is an artefact of iteration rather than a contract,
// so the parser carries one local flag to make the precedence explicit.
//
// NOT UNDER TEST HERE: suspension lifecycle or timing semantics (N-48), the
// serializer's spelling, the general unknown-key policy, and duplicate handling for
// repetitions of a single spelling.  Case H pins the unknown-key behaviour as it is
// precisely so this test is not read as an invitation to change it.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <unistd.h>

#include "DeviceParameterSet.h"
#include "XMLWriter.h"
#include "rapidxml/rapidxml.hpp"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER DeviceParameterSet::DeserializeFromXml "
	"canonical_suspend_erase_time_for_read_key_is_accepted";

const char* const kCanonical = "Preferred_suspend_erase_time_for_read";
const char* const kLegacy    = "Prefered_suspend_erase_time_for_read";

// Distinctive, and distinct from every default in this parameter set, so no
// assertion can pass by coinciding with a value the parser never wrote.
const unsigned long long kCanonicalValue = 123456789ULL;
const unsigned long long kLegacyValue    = 222222222ULL;

// The compiled defaults of the three suspension-timing fields.
const unsigned long long kDefaultEraseForRead  = 700000ULL;
const unsigned long long kDefaultEraseForWrite = 700000ULL;
const unsigned long long kDefaultWriteForRead  = 100000ULL;

int failures = 0;

bool check(bool ok, const std::string& what, unsigned long long got, unsigned long long want)
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what
	          << "  (got " << got << ", want " << want << ")" << std::endl;
	if (!ok) { ++failures; }
	return ok;
}

bool checkText(bool ok, const std::string& what, const std::string& detail = "")
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!ok) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return ok;
}

std::string element(const char* name, unsigned long long value)
{
	std::ostringstream o; o << "\t<" << name << ">" << value << "</" << name << ">\n";
	return o.str();
}

std::string document(const std::string& body)
{
	return "<Device_Parameter_Set>\n" + body + "</Device_Parameter_Set>\n";
}

// Every case starts from the compiled defaults, so the cases are independent and a
// value observed afterwards can only have come from the document just parsed.
void resetSuspensionFields()
{
	DeviceParameterSet::Preferred_suspend_erase_time_for_read  = kDefaultEraseForRead;
	DeviceParameterSet::Preferred_suspend_erase_time_for_write = kDefaultEraseForWrite;
	DeviceParameterSet::Preferred_suspend_write_time_for_read  = kDefaultWriteForRead;
}

// Parses a Device_Parameter_Set document through the real production parser.
// Returns false only if the document itself is malformed.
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

unsigned long long parseEraseForRead(const std::string& body)
{
	resetSuspensionFields();
	if (!parse(document(body))) { return 0; }
	return DeviceParameterSet::Preferred_suspend_erase_time_for_read;
}

// The serializer only writes to a file, so these go to a scratch path outside the
// repository: tests/unit is the working directory of the harness, and the unit
// Makefile's contract is that no test writes a build artifact anywhere in the tree.
std::string scratchPath(const char* stem)
{
	const char* tmp = std::getenv("TMPDIR");
	std::ostringstream o;
	o << (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp");
	std::string dir = o.str();
	if (!dir.empty() && dir[dir.size() - 1] != '/') { dir += '/'; }
	std::ostringstream full;
	full << dir << "mqsim_n56_" << stem << "_" << (long)getpid() << ".xml";
	return full.str();
}

// Serializes the whole parameter set exactly as production does and returns the text.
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

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  The canonical key -- the one the serializer writes -- is accepted. ----
	check(parseEraseForRead(element(kCanonical, kCanonicalValue)) == kCanonicalValue,
		"A: the canonical key is parsed",
		parseEraseForRead(element(kCanonical, kCanonicalValue)), kCanonicalValue);

	// ---- B.  The legacy misspelling still works. ----------------------------------
	check(parseEraseForRead(element(kLegacy, kCanonicalValue)) == kCanonicalValue,
		"B: the legacy misspelling is still accepted, so an out-of-tree configuration "
		"that used it keeps working",
		parseEraseForRead(element(kLegacy, kCanonicalValue)), kCanonicalValue);

	// ---- C and D.  Canonical wins, in either document order. ----------------------
	const unsigned long long canonical_first =
		parseEraseForRead(element(kCanonical, kCanonicalValue) + element(kLegacy, kLegacyValue));
	const unsigned long long legacy_first =
		parseEraseForRead(element(kLegacy, kLegacyValue) + element(kCanonical, kCanonicalValue));

	check(canonical_first == kCanonicalValue,
		"C: both spellings, canonical listed first -- the canonical value wins",
		canonical_first, kCanonicalValue);
	check(legacy_first == kCanonicalValue,
		"D: both spellings, legacy listed first -- the canonical value still wins",
		legacy_first, kCanonicalValue);
	check(canonical_first == legacy_first,
		"C=D: the outcome does not depend on document order, so the precedence is a "
		"contract and not an artefact of iteration order",
		legacy_first, canonical_first);

	// ---- E.  The serializer emits the canonical spelling, and only that. ----------
	{
		resetSuspensionFields();
		DeviceParameterSet::Preferred_suspend_erase_time_for_read = kCanonicalValue;
		const std::string emitted = serialize("serialized");

		const std::string expected =
			"<" + std::string(kCanonical) + ">" + std::to_string(kCanonicalValue)
			+ "</" + std::string(kCanonical) + ">";
		checkText(emitted.find(expected) != std::string::npos,
			"E: the serializer emits the canonical key carrying the value",
			"expected to find: " + expected);
		// The legacy spelling is a strict prefix-differing string; searching for it
		// directly would also match inside the canonical one, so bracket it.
		checkText(emitted.find("<" + std::string(kLegacy) + ">") == std::string::npos,
			"E: and never emits the legacy misspelling");
	}

	// ---- F.  The round trip is lossless. ------------------------------------------
	{
		resetSuspensionFields();
		const bool parsed_ok = parse(document(element(kCanonical, kCanonicalValue)));
		const unsigned long long after_parse =
			DeviceParameterSet::Preferred_suspend_erase_time_for_read;
		const std::string emitted = serialize("roundtrip");
		resetSuspensionFields();
		parse(emitted);
		const unsigned long long after_reparse =
			DeviceParameterSet::Preferred_suspend_erase_time_for_read;

		checkText(parsed_ok, "F: the input document parses");
		check(after_parse == kCanonicalValue,
			"F: parsing a canonical document yields the configured value",
			after_parse, kCanonicalValue);
		check(after_reparse == kCanonicalValue,
			"F: re-parsing MQSim's OWN serialized output recovers that value -- the round "
			"trip config -> parse -> serialize -> parse is lossless",
			after_reparse, kCanonicalValue);
	}

	// ---- G.  The two sibling suspension keys are untouched. -----------------------
	{
		resetSuspensionFields();
		parse(document(element("Preferred_suspend_erase_time_for_write", kCanonicalValue)
		             + element("Preferred_suspend_write_time_for_read", kLegacyValue)));
		check(DeviceParameterSet::Preferred_suspend_erase_time_for_write == kCanonicalValue,
			"G: Preferred_suspend_erase_time_for_write still parses",
			DeviceParameterSet::Preferred_suspend_erase_time_for_write, kCanonicalValue);
		check(DeviceParameterSet::Preferred_suspend_write_time_for_read == kLegacyValue,
			"G: Preferred_suspend_write_time_for_read still parses",
			DeviceParameterSet::Preferred_suspend_write_time_for_read, kLegacyValue);

		const std::string emitted = serialize("siblings");
		checkText(emitted.find("<Preferred_suspend_erase_time_for_write>"
			+ std::to_string(kCanonicalValue) + "</") != std::string::npos
			&& emitted.find("<Preferred_suspend_write_time_for_read>"
			+ std::to_string(kLegacyValue) + "</") != std::string::npos,
			"G: and both siblings round-trip through the serializer unchanged");
	}

	// ---- H.  Unknown-key behaviour is unchanged: ignored, no throw. ---------------
	{
		resetSuspensionFields();
		bool threw = false;
		try {
			parse(document(element("Totally_Unknown_Key_For_N56", 7ULL)));
		} catch (...) {
			threw = true;
		}
		checkText(!threw, "H: an unrecognised element does not throw");
		check(DeviceParameterSet::Preferred_suspend_erase_time_for_read == kDefaultEraseForRead,
			"H: and leaves the defaults alone -- the existing silently-ignore policy is "
			"pinned here, not changed",
			DeviceParameterSet::Preferred_suspend_erase_time_for_read, kDefaultEraseForRead);
	}

	// ---- I.  What every tracked configuration actually asks for. ------------------
	// All 65 declare 700000, which is also the compiled default, so the effective
	// value is 700000 before and after this repair.  This is why no committed result
	// moves, and the assertion says so rather than leaving it to be inferred.
	check(parseEraseForRead(element(kCanonical, kDefaultEraseForRead)) == kDefaultEraseForRead,
		"I: the value every tracked configuration declares, 700000, resolves to 700000",
		parseEraseForRead(element(kCanonical, kDefaultEraseForRead)), kDefaultEraseForRead);

	resetSuspensionFields();
	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
