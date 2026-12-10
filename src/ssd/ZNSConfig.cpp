#include "ZNSConfig.h"

#include <string>

namespace
{
	// Returns the smallest power of two >= v. v is assumed > 0 here; for v==0 we
	// would loop indefinitely, but callers guarantee at least one sector per zone.
	unsigned int round_up_pow2(unsigned int v)
	{
		if (v <= 1) return 1;
		unsigned int p = 1;
		while (p < v) p <<= 1;
		return p;
	}
}

namespace SSD_Components
{
	ZNSConfig::ZNSConfig(unsigned int flash_channel_count,
						 unsigned int chip_no_per_channel,
						 unsigned int die_no_per_chip,
						 unsigned int plane_no_per_die,
						 unsigned int block_no_per_plane,
						 unsigned int page_no_per_block,
						 unsigned int sectors_per_page,
						 unsigned int stripe_channels,
						 unsigned int stripe_chips,
						 unsigned int stripe_dies,
						 unsigned int stripe_planes,
						 unsigned int blocks_per_zone,
						 unsigned int max_open_resources,
						 unsigned int max_active_resources,
						 unsigned int zone_append_size_limit_kb,
						 unsigned int page_capacity_bytes)
		: max_open_resources_(max_open_resources),
		  max_active_resources_(max_active_resources),
		  zone_append_size_limit_kb_(zone_append_size_limit_kb),
		  stripe_channels_(stripe_channels),
		  stripe_chips_(stripe_chips),
		  stripe_dies_(stripe_dies),
		  stripe_planes_(stripe_planes),
		  blocks_per_zone_(blocks_per_zone)
	{
		// Zones are die-stripes: (stripe_channels x stripe_chips x stripe_dies x stripe_planes)
		// physical blocks per zone, blocks_per_zone deep. Pre-validated to tile evenly,
		// so integer division is exact.
		num_channel_groups_ = flash_channel_count / stripe_channels;
		num_chip_groups_ = chip_no_per_channel / stripe_chips;
		num_die_groups_ = die_no_per_chip / stripe_dies;
		num_plane_groups_ = plane_no_per_die / stripe_planes;
		num_groups_ = num_channel_groups_ * num_chip_groups_ * num_die_groups_ * num_plane_groups_;

		total_zones_ = num_groups_ * (block_no_per_plane / blocks_per_zone);

		zone_capacity_sectors_ =
			stripe_channels * stripe_chips * stripe_dies * stripe_planes *
			blocks_per_zone * page_no_per_block * sectors_per_page;

		// Zone size is the LBA stride; NVMe ZNS hosts assume a power-of-two stride
		// so they can compute zone_id from LBA via shift. We pad to next pow2.
		zone_size_sectors_ = round_up_pow2(zone_capacity_sectors_);

		// ZASL: convert KiB -> sectors. 0 means "no limit, defaults to Zone Cap".
		if (zone_append_size_limit_kb_ == 0)
		{
			zone_append_size_limit_sectors_ = zone_capacity_sectors_;
		}
		else
		{
			const unsigned int sector_bytes = 512;
			zone_append_size_limit_sectors_ = (zone_append_size_limit_kb_ * 1024u) / sector_bytes;
			// Cap at zone capacity -- ZASL > ZoneCap is meaningless.
			if (zone_append_size_limit_sectors_ > zone_capacity_sectors_)
			{
				zone_append_size_limit_sectors_ = zone_capacity_sectors_;
			}
		}

		// page_capacity_bytes is currently informational; preserved to keep the API
		// stable as P2+ uses it for sub-zone accounting. Suppress unused warnings.
		(void)page_capacity_bytes;
	}

	void ZNSConfig::GroupBaseForZone(unsigned int zone_id, unsigned int& channel_base,
		unsigned int& chip_base, unsigned int& die_base, unsigned int& plane_base) const noexcept
	{
		// Round-robin: consecutive zones land in consecutive groups, wrapping
		// once every zone has been assigned a group and reuse begins. This is
		// MQSim's own deterministic modeling choice (not a claim about how any
		// particular commercial ZNS SSD's firmware actually assigns zones --
		// that is proprietary and, in the Z-LFS paper's own case, only inferred
		// from conflict probing, not vendor-documented); it is independently
		// consistent with that paper's own inference, which is why it was
		// chosen (see P2-R3.4b).
		unsigned int group_id = zone_id % num_groups_;

		// Decoded least-significant-first (channel fastest, then chip, then
		// die, then plane) -- the same ordering getAddressFromLPA already uses
		// for its own intra-group decode, so the two compose consistently.
		unsigned int channel_group = group_id % num_channel_groups_;
		unsigned int chip_group = (group_id / num_channel_groups_) % num_chip_groups_;
		unsigned int die_group = (group_id / (num_channel_groups_ * num_chip_groups_)) % num_die_groups_;
		unsigned int plane_group = (group_id / (num_channel_groups_ * num_chip_groups_ * num_die_groups_)) % num_plane_groups_;

		channel_base = channel_group * stripe_channels_;
		chip_base = chip_group * stripe_chips_;
		die_base = die_group * stripe_dies_;
		plane_base = plane_group * stripe_planes_;
	}
}
