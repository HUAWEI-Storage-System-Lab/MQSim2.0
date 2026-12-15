#ifndef STRIPEPLACEMENTPOLICY_H
#define STRIPEPLACEMENTPOLICY_H

#include "DpuPageSplitter.h"
#include "DpuPlacementPolicy.h"

namespace SplitFTLComponents
{
	/* Round-robin striping of system pages across the backends, in stripe units
	 * of P whole pages (DPUParameterSet::Stripe_Unit_Sectors):
	 *
	 *     backend_ssd_id = (system_lpa / P) % N
	 *     backend_lpa    = (system_lpa / (P * N)) * P + system_lpa % P
	 *
	 * P = 1, the default, is the per-page stripe (system_lpa % N, system_lpa / N).
	 * The arithmetic is DpuPageSplitter's.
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
		StripePlacementPolicy(unsigned int backend_count, std::string name,
			unsigned int pages_per_stripe_unit = 1)
			: backend_count_(backend_count), pages_per_stripe_unit_(pages_per_stripe_unit),
			  name_(std::move(name)) {}

		DpuPlacementDecision Resolve(const DpuPlacementRequest& request) override
		{
			DpuPlacementDecision decision;
			decision.Backend_ssd_id = DpuPageSplitter::SsdIdForPage(request.System_lpa,
				backend_count_, pages_per_stripe_unit_);
			decision.Backend_lpa = DpuPageSplitter::BackendLpaForPage(request.System_lpa,
				backend_count_, pages_per_stripe_unit_);
			return decision;
		}

		std::string Name() const override { return name_; }
		unsigned int PagesPerStripeUnit() const { return pages_per_stripe_unit_; }

	private:
		unsigned int backend_count_;
		unsigned int pages_per_stripe_unit_;
		std::string name_;
	};
}

#endif // !STRIPEPLACEMENTPOLICY_H
