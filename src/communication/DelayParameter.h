#ifndef DELAYPARAMETER_H
#define DELAYPARAMETER_H

#include <stdexcept>
#include <string>

#include "../sim/Sim_Defs.h"

namespace Communication_Components
{
	/* This header owns the PCIe propagation delay parameter, described below, and
	 * alongside it the bound and the parser that EVERY delay parameter in the
	 * simulator shares -- including the DPU's backend completion-processing delay,
	 * which is not a transport delay at all.  Those two are deliberately named
	 * without a subsystem: see DELAY_PARAMETER_MAX_NS and ParseBoundedDelayNs.
	 *
	 * PCIe PROPAGATION DELAY: the time a message spends in flight after the link
	 * has finished serializing it.
	 *
	 * Units are NANOSECONDS, the simulator's own unit, so nothing converts it and
	 * a configured value is exactly what is added to a delivery timestamp.
	 *
	 * It is ONE-WAY and PER MESSAGE, not per request.  A single host read crosses
	 * the link four times -- the submission doorbell, the command fetch, that
	 * fetch's response, and the completion entry -- and is charged once per
	 * crossing, because that is what a propagation delay is.  Per-request latency
	 * is therefore a multiple of this value that depends on the message pattern,
	 * and the two must not be conflated.
	 *
	 * It does NOT occupy the link.  Serialization time is what holds the wire;
	 * propagation is flight time behind it, so a message in flight does not stop
	 * the next one from being serialized.  See PCIeLink::ExecuteSimulatorEvent.
	 *
	 * Zero is the default and means no propagation, so a configuration written
	 * before this parameter existed describes exactly the device it always did.
	 * Omitting the element and stating 0 are indistinguishable: the parameter
	 * sets' own defaults are 0, so the value that reaches the link is the same
	 * either way, and the physical-configuration digest sees one configuration. */
	constexpr sim_time_type PCIE_PROPAGATION_DELAY_DEFAULT_NS = 0;

	/* The upper bound every delay parameter validated here shares.  One second is
	 * orders of magnitude above any of the latencies they describe, and still
	 * leaves `Simulator->Time() + delay` more than eight orders of magnitude short
	 * of overflowing a 64-bit nanosecond clock.  A backstop against a nonsensical
	 * configuration, not a modelling limit. */
	constexpr sim_time_type DELAY_PARAMETER_MAX_NS = 1000000000ULL;

	/* Parse a configured delay in nanoseconds, REJECTING rather than repairing.
	 *
	 * Shared by every bounded delay parameter, not just the PCIe ones: the two
	 * transport propagation delays and the DPU's backend completion-processing
	 * delay all accept the same shape of value, so they validate it in one place
	 * rather than three.  `parameter_name` is what each diagnostic leads with, so
	 * a rejection names the field the configuration actually got wrong instead of
	 * describing it as somebody else's parameter.
	 *
	 * std::stoull on its own is not enough, which is why this exists: it accepts
	 * a leading '-' and returns the two's-complement wrap, so "-1" would arrive
	 * as 18446744073709551615 ns. It also accepts trailing rubbish after a valid
	 * prefix. Both are rejected here and loudly, because silently clamping or
	 * wrapping a latency turns a typo into a plausible-looking result -- which is
	 * the one outcome a timing parameter must never produce. */
	inline sim_time_type ParseBoundedDelayNs(const std::string& text,
		const char* parameter_name)
	{
		const auto first = text.find_first_not_of(" \t\r\n");
		const auto last = text.find_last_not_of(" \t\r\n");
		const std::string value = (first == std::string::npos)
			? std::string()
			: text.substr(first, last - first + 1);

		if (value.empty()) {
			PRINT_ERROR(parameter_name << " is empty. It is a delay in nanoseconds and "
				<< "must be a whole number from 0 to "
				<< DELAY_PARAMETER_MAX_NS << ".")
		}
		/* Digits only.  This is what rejects "-1", "+1", "1.5", "1e3" and "12ns"
		 * -- every one of which std::stoull would either wrap or truncate. */
		if (value.find_first_not_of("0123456789") != std::string::npos) {
			PRINT_ERROR(parameter_name << " is \"" << value << "\", which is not a whole "
				<< "number of nanoseconds. A delay cannot be negative, signed, fractional "
				<< "or suffixed; use a value from 0 to "
				<< DELAY_PARAMETER_MAX_NS << ".")
		}

		sim_time_type parsed = 0;
		try {
			parsed = (sim_time_type)std::stoull(value);
		} catch (const std::out_of_range&) {
			PRINT_ERROR(parameter_name << " is \"" << value << "\", which does not fit in "
				<< "the simulator's 64-bit nanosecond clock. Use a value from 0 to "
				<< DELAY_PARAMETER_MAX_NS << ".")
		}

		if (parsed > DELAY_PARAMETER_MAX_NS) {
			PRINT_ERROR(parameter_name << " is " << parsed << " ns, which is past the "
				<< DELAY_PARAMETER_MAX_NS << " ns (one second) these parameters accept. "
				<< "The latencies they describe are nanoseconds to microseconds; a value "
				<< "this large is a configuration error, and clamping it silently would "
				<< "hide that.")
		}
		return parsed;
	}
}

#endif // !DELAYPARAMETER_H
