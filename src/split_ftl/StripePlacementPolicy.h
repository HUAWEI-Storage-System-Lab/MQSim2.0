#ifndef STRIPEPLACEMENTPOLICY_H
#define STRIPEPLACEMENTPOLICY_H

#include "DpuPlacementPolicy.h"

namespace SplitFTLComponents
{
	/* Round-robin striping of system pages across the backends:
	 *
	 *     backend_ssd_id = system_lpa % N
	 *     backend_lpa    = system_lpa / N
	 *
	 * Stateless, deterministic, no mapping table, no garbage-collection or
	 * wear-levelling state, no cache, and OnComplete is a no-op.  Every backend
	 * SSD keeps its own device-resident FTL and manages its own flash.
	 *
	 * BOTH shipped modes use this policy, because both already did.  The JBOF
	 * routing added in Stage 6B.6 is this formula, and HostFTLSimple's was
	 * algebraically the same with a hard-coded 8-sector unit in place of the page
	 * -- see splitftl_simple_policy.md for the derivation.  Two configuration
	 * names selecting one policy is an honest statement of the current state, not
	 * an omission: no SplitFTL-specific placement behaviour existed to preserve.
	 */
	class StripePlacementPolicy : public DpuPlacementPolicy
	{
	public:
		StripePlacementPolicy(unsigned int backend_count, std::string name)
			: backend_count_(backend_count), name_(std::move(name)) {}

		DpuPlacementDecision Resolve(const DpuPlacementRequest& request) override
		{
			DpuPlacementDecision decision;
			decision.Backend_ssd_id = (unsigned int)(request.System_lpa % (LHA_type)backend_count_);
			decision.Backend_lpa = request.System_lpa / (LHA_type)backend_count_;
			return decision;
		}

		std::string Name() const override { return name_; }

	private:
		unsigned int backend_count_;
		std::string name_;
	};
}

#endif // !STRIPEPLACEMENTPOLICY_H
