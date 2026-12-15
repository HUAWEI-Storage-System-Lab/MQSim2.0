#ifndef DPUPAGESPLITTER_H
#define DPUPAGESPLITTER_H

#include <vector>

#include "../ssd/SSD_Defs.h"

namespace SplitFTLComponents
{
	/* The shared DPU page decomposition, used by every placement policy.
	 *
	 * A DPU terminates the NVMe-oF transport, cuts a host command at every logical
	 * page boundary it crosses, asks the configured placement policy where each
	 * page belongs, dispatches the pieces concurrently and joins their
	 * completions.  This file owns the cutting and the address arithmetic that is
	 * common to every policy; WHERE a page goes is the policy's decision and lives
	 * behind DpuPlacementPolicy.
	 *
	 * SsdIdFor/BackendLbaFor below are the SIMPLE STRIPE, which is what both
	 * shipped policies happen to use.  They are kept here because the splitter
	 * needs the page arithmetic anyway and because the stripe is the reference a
	 * richer policy is compared against -- not because a policy is obliged to use
	 * them.  With K logical blocks per page and N backend SSDs:
	 *
	 *     system_lpa     = H / K
	 *     ssd_id         = system_lpa % N
	 *     ssd_local_lpa  = system_lpa / N
	 *     offset_in_page = H % K
	 *     backend_lba    = ssd_local_lpa * K + offset_in_page
	 *
	 * Round-robin at page granularity, so consecutive pages land on consecutive
	 * SSDs and fold back to SSD 0 after SSD N-1.
	 *
	 * The round-robin unit is one page by default, the formula above.
	 * DPUParameterSet::Stripe_Unit_Sectors widens it to P whole pages:
	 *
	 *     stripe         = system_lpa / P
	 *     ssd_id         = stripe % N
	 *     ssd_local_lpa  = (stripe / N) * P + system_lpa % P
	 *
	 * P = 1 gives the per-page formula.  Commands are still cut at every page
	 * boundary.
	 *
	 * These are pure functions of (H, K, N, P) with no simulator state, which is
	 * what lets the mapping be verified exhaustively rather than sampled -- see
	 * tests/unit/test_jbof_stripe_mapping.cpp and
	 * tests/unit/test_dpu_stripe_unit_mapping.cpp.  Validation of K, N and P
	 * belongs to the builder, which refuses an impossible configuration before
	 * anything is constructed; these functions assume it has run.
	 */
	struct DpuPageFragment
	{
		LHA_type Host_LBA = 0;      // where this piece starts in the aggregate namespace
		LHA_type Backend_LBA = 0;   // where it starts on its backend SSD
		unsigned int Length = 0;    // logical blocks, always >= 1
		unsigned int Ssd_id = 0;
	};

	class DpuPageSplitter
	{
	public:
		static inline LHA_type SystemLpaFor(LHA_type host_lba, unsigned int blocks_per_page)
		{
			return host_lba / (LHA_type)blocks_per_page;
		}

		/* Page-level stripe, also used by StripePlacementPolicy::Resolve(). */
		static inline unsigned int SsdIdForPage(LHA_type system_lpa, unsigned int backend_count,
			unsigned int pages_per_stripe_unit = 1)
		{
			const LHA_type stripe = system_lpa / (LHA_type)pages_per_stripe_unit;
			return (unsigned int)(stripe % (LHA_type)backend_count);
		}

		static inline LHA_type BackendLpaForPage(LHA_type system_lpa, unsigned int backend_count,
			unsigned int pages_per_stripe_unit = 1)
		{
			const LHA_type unit = (LHA_type)pages_per_stripe_unit;
			const LHA_type stripe = system_lpa / unit;
			return (stripe / (LHA_type)backend_count) * unit + system_lpa % unit;
		}

		static inline unsigned int SsdIdFor(LHA_type host_lba, unsigned int blocks_per_page,
			unsigned int backend_count, unsigned int pages_per_stripe_unit = 1)
		{
			return SsdIdForPage(SystemLpaFor(host_lba, blocks_per_page), backend_count,
				pages_per_stripe_unit);
		}

		static inline LHA_type BackendLbaFor(LHA_type host_lba, unsigned int blocks_per_page,
			unsigned int backend_count, unsigned int pages_per_stripe_unit = 1)
		{
			const LHA_type system_lpa = SystemLpaFor(host_lba, blocks_per_page);
			const LHA_type ssd_local_lpa = BackendLpaForPage(system_lpa, backend_count,
				pages_per_stripe_unit);
			const LHA_type offset_in_page = host_lba % (LHA_type)blocks_per_page;
			return ssd_local_lpa * (LHA_type)blocks_per_page + offset_in_page;
		}

		/* Cuts [start_lba, start_lba + length) into maximal pieces, each wholly
		 * inside one JBOF page and therefore wholly on one SSD.  Appends to `out`.
		 *
		 * The pieces cover the interval exactly: no gap, no overlap, no duplicated
		 * or dropped block, and their lengths sum to `length`.  A request that lies
		 * inside a single page yields exactly one piece, so the aligned case pays
		 * nothing for the general one.
		 *
		 * Terminates because every iteration consumes at least one block: the
		 * offset within a page is strictly less than blocks_per_page, so the number
		 * of blocks remaining in the current page is at least one. */
		static void Split(LHA_type start_lba, LHA_type length, unsigned int blocks_per_page,
			unsigned int backend_count, std::vector<DpuPageFragment>& out,
			unsigned int pages_per_stripe_unit = 1);
	};
}

#endif // !DPUPAGESPLITTER_H
