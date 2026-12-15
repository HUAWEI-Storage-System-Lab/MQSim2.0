#include "DpuPageSplitter.h"

namespace SplitFTLComponents
{
	void DpuPageSplitter::Split(LHA_type start_lba, LHA_type length, unsigned int blocks_per_page,
		unsigned int backend_count, std::vector<DpuPageFragment>& out,
		unsigned int pages_per_stripe_unit)
	{
		LHA_type host_lba = start_lba;
		LHA_type remaining = length;
		while (remaining > 0) {
			const LHA_type offset_in_page = host_lba % (LHA_type)blocks_per_page;
			const LHA_type blocks_left_in_page = (LHA_type)blocks_per_page - offset_in_page;
			const LHA_type take = remaining < blocks_left_in_page ? remaining : blocks_left_in_page;

			DpuPageFragment fragment;
			fragment.Host_LBA = host_lba;
			fragment.Backend_LBA = BackendLbaFor(host_lba, blocks_per_page, backend_count,
				pages_per_stripe_unit);
			fragment.Length = (unsigned int)take;
			fragment.Ssd_id = SsdIdFor(host_lba, blocks_per_page, backend_count, pages_per_stripe_unit);
			out.push_back(fragment);

			host_lba += take;
			remaining -= take;
		}
	}
}
