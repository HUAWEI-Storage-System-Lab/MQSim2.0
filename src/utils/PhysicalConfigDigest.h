#ifndef PHYSICAL_CONFIG_DIGEST_H
#define PHYSICAL_CONFIG_DIGEST_H

#include <cstdint>
#include <string>

#include "../storage_subsystem/StorageSubsystemParameterSet.h"

namespace Utils
{
	/* RUN PROVENANCE: which physical storage configuration a run actually resolved.
	 *
	 * The digest is taken over the EFFECTIVE configuration, not over the input
	 * document.  `StorageSubsystemParameterSet` holds the values after parsing,
	 * after defaults have been applied and after validation, so re-serializing it
	 * yields what the simulator is about to build -- which is the thing worth
	 * identifying.  Hashing the XML instead would make two identical devices
	 * disagree over a comment, a reordered element or a different filename, and
	 * would make a configuration that omits a field disagree with one that states
	 * that field's default explicitly.
	 *
	 * Equally, it is not a hand-kept list of interesting fields.  Such a list stops
	 * covering a parameter the day somebody adds one and forgets this file; taking
	 * the parameter set's own serializer means a new physical parameter is in the
	 * digest the moment it is in the configuration.
	 *
	 * WHAT IS IN SCOPE is exactly what that parameter set carries: the subsystem
	 * type, the backend device count, the SSD controller and device parameters,
	 * flash geometry and media timing, over-provisioning, FTL and address-mapping
	 * organisation, GC and wear-levelling policy, the data cache, the device-side
	 * queue configuration, the device's own RNG seed -- which is physical, because
	 * it drives GC/WL victim selection -- and the DPU, SplitFTL and fabric
	 * parameters.  Nothing from the workload is in that set, so nothing from the
	 * workload reaches the digest: no flow type, no trace path, no workload seed,
	 * no label, and no output filename.
	 */

	// Bump when the canonical form changes meaning, so an old digest is never
	// silently compared against a new one computed under different rules.
	constexpr const char* PHYSICAL_CONFIG_SCHEMA_VERSION = "mqsim.physical-config/1";

	// Names the algorithm in the output; see ConfigFingerprint for what it is.
	constexpr const char* PHYSICAL_CONFIG_DIGEST_ALGORITHM = "FNV-1a-64";

	/* The canonical text the digest is taken over.
	 *
	 * The parameter set's own serializer output, with every line stripped of
	 * leading and trailing whitespace and blank lines dropped, prefixed by the
	 * schema version.  Indentation, line endings and blank lines therefore cannot
	 * move the digest, while no value can hide: each remains on its own line.
	 * The schema version is part of the hashed text rather than merely reported
	 * beside it, so two runs under different canonicalisation rules cannot
	 * collide.
	 *
	 * ONE value is normalised rather than taken as serialized: Backend_Queue_Depth,
	 * whose configured zero is a "not stated" sentinel rather than a depth.  It is
	 * resolved through SplitFTLComponents::ResolveBackendQueueDepth -- the same
	 * rule the storage-subsystem builder resolves with, shared rather than copied
	 * -- so that omitting the field, setting it to 0 and stating its default
	 * outright all describe one device and digest alike, while a genuinely
	 * different depth still digests differently.  This is normalisation of a
	 * sentinel, not of distinct configurations: no other field is adjusted, and
	 * two configurations whose effective depths differ are never conflated. */
	std::string CanonicalPhysicalConfig(StorageSubsystemParameterSet& parameters);

	/* A 64-bit FNV-1a fingerprint of that text, lower-case hex, 16 characters,
	 * most significant nibble first.
	 *
	 * This is an EQUALITY FINGERPRINT for configurations a campaign generates, in
	 * the same form the tree already uses for its other configuration digests --
	 * not a collision-resistant hash, and not suitable as a security boundary. */
	std::string ConfigFingerprint(const std::string& canonical_text);
}

#endif // !PHYSICAL_CONFIG_DIGEST_H
