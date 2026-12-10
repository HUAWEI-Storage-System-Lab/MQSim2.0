#include "PhysicalConfigDigest.h"

#include <sstream>

#include "XMLWriter.h"
#include "../split_ftl/DPUParameterSet.h"

namespace Utils
{
	std::string CanonicalPhysicalConfig(StorageSubsystemParameterSet& parameters)
	{
		XmlWriter writer;
		writer.OpenString();
		parameters.SerializeToXml(writer);
		const std::string raw = writer.TakeString();

		/* Backend_Queue_Depth is serialized AS CONFIGURED, and a configured zero
		 * means "not stated" rather than a depth of zero -- so the serialized
		 * value is the one field in this document that is not yet the effective
		 * one.  Resolve it through the subsystem builder's own rule, so a
		 * configuration that omits the field, one that sets it to 0 and one that
		 * states the default outright all describe the same device and therefore
		 * digest the same.  The resolver is shared, not reimplemented: if the
		 * builder's rule changes, this moves with it.
		 *
		 * Substituted on the canonical text rather than by adjusting the
		 * parameter set, because Backend_Queue_Depth is a static member -- there
		 * is no private copy to adjust, and writing to it to compute a digest
		 * would mutate the configuration the run is about to build from.
		 *
		 * Deliberately the ONLY such substitution.  Every other value is taken
		 * exactly as the parameter set serializes it. */
		const std::string queue_depth_open = "<Backend_Queue_Depth>";
		const std::string effective_queue_depth =
			queue_depth_open
			+ std::to_string(SplitFTLComponents::ResolveBackendQueueDepth(
				parameters.DPU_Configuration.Backend_Queue_Depth))
			+ "</Backend_Queue_Depth>";

		std::ostringstream canonical;
		canonical << PHYSICAL_CONFIG_SCHEMA_VERSION << '\n';

		std::istringstream lines(raw);
		std::string line;
		while (std::getline(lines, line)) {
			const auto first = line.find_first_not_of(" \t\r\n");
			if (first == std::string::npos) {
				continue;                                  // indentation or blank
			}
			const auto last = line.find_last_not_of(" \t\r\n");
			const std::string trimmed = line.substr(first, last - first + 1);

			// The element name is unique across the whole parameter set, and the
			// trailing '>' means a longer name cannot share this prefix.
			if (trimmed.compare(0, queue_depth_open.size(), queue_depth_open) == 0) {
				canonical << effective_queue_depth << '\n';
			} else {
				canonical << trimmed << '\n';
			}
		}
		return canonical.str();
	}

	std::string ConfigFingerprint(const std::string& canonical_text)
	{
		uint64_t hash = 0xCBF29CE484222325ULL;             // FNV-1a 64-bit offset basis
		for (unsigned char c : canonical_text) {
			hash ^= static_cast<uint64_t>(c);
			hash *= 0x100000001B3ULL;                      // FNV-1a 64-bit prime
		}

		// Fixed 16 hex digits, most significant nibble first.  Written by hand
		// rather than through a stream manipulator so neither the locale nor the
		// stream's flags can alter the representation.
		static const char* const digits = "0123456789abcdef";
		std::string out;
		out.reserve(16);
		for (int shift = 60; shift >= 0; shift -= 4) {
			out.push_back(digits[(hash >> shift) & 0xF]);
		}
		return out;
	}
}
