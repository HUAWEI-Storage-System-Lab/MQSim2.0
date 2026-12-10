#ifndef ZNSCONFIG_H
#define ZNSCONFIG_H

#include <string>

#include "../utils/XMLWriter.h"

namespace SSD_Components
{
	// ZNSConfig owns the derived zone geometry (Total_Zones, Zone_Capacity_Sectors,
	// Zone_Size_Sectors) computed from the device parameter set, plus the controller
	// resource limits (MOR, MAR, ZASL). It is constructed once at builder time and
	// queried by everything that needs to know the zone layout.
	//
	// P1 scope: store the geometry and emit it as a <SSDDevice.ZNS .../> section in
	// the simulation report. Later phases (P2+) layer real zone state on top --
	// per-zone WP, state machine, append accounting -- and reuse the same instance.
	class ZNSConfig
	{
	public:
		// Stripe / flash inputs are validated by DeviceParameterSet::ValidateAndAbortOnError
		// before we ever get here, so the constructor takes them as preconditions and
		// computes derived values once.
		ZNSConfig(unsigned int flash_channel_count,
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
				  unsigned int page_capacity_bytes);

		// --- Derived geometry ---
		unsigned int TotalZones() const noexcept { return total_zones_; }
		// Number of sectors actually backed by flash inside one zone (physical capacity).
		unsigned int ZoneCapacitySectors() const noexcept { return zone_capacity_sectors_; }
		// LBA stride between zones (>= ZoneCapacitySectors, rounded up to next pow2).
		// Hosts walk zones by zone_id * zone_size_sectors; the tail [cap, size) is
		// not backed by flash and reads as zeros.
		unsigned int ZoneSizeSectors() const noexcept { return zone_size_sectors_; }

		// --- Resource limits ---
		unsigned int MaxOpenResources() const noexcept { return max_open_resources_; }
		unsigned int MaxActiveResources() const noexcept { return max_active_resources_; }
		// Zone Append Size Limit in 512B sectors. 0 means "no limit" (= ZoneCapacity).
		unsigned int ZoneAppendSizeLimitSectors() const noexcept { return zone_append_size_limit_sectors_; }
		unsigned int ZoneAppendSizeLimitKB() const noexcept { return zone_append_size_limit_kb_; }

		// --- Stripe geometry (preserved for reporting) ---
		unsigned int StripeChannels() const noexcept { return stripe_channels_; }
		unsigned int StripeChips() const noexcept { return stripe_chips_; }
		unsigned int StripeDies() const noexcept { return stripe_dies_; }
		unsigned int StripePlanes() const noexcept { return stripe_planes_; }
		unsigned int BlocksPerZone() const noexcept { return blocks_per_zone_; }

		// --- Zone-to-physical-stripe-group mapping (P2-R3.4c) ---
		//
		// A "stripe group" is one (stripe_channels x stripe_chips x stripe_dies x
		// stripe_planes)-sized physical region -- exactly the unit TotalZones()
		// already divides the device into (num_groups_, the product of the four
		// per-dimension group counts below; TotalZones() == num_groups_ *
		// zones_per_group, where zones_per_group = block_no_per_plane /
		// blocks_per_zone). Before this fix, a zone's physical address was
		// computed purely from its own intra-zone page offset, so every zone
		// landed in the same group (group 0) regardless of zone_id -- confirmed
		// by source inspection (P2-R3.4a) and by a failing test (P2-R3.4c Stage
		// A). This assigns each zone a group round-robin, so different zones get
		// different physical channel/chip/die/plane base coordinates.
		unsigned int NumGroups() const noexcept { return num_groups_; }
		// Decodes zone_id's assigned group into base channel/chip/die/plane
		// indices (the lowest index of that zone's stripe in each dimension);
		// the caller adds its own existing intra-zone stripe offset on top of
		// these bases. Single source of truth for "which group a zone belongs
		// to" -- every call site that needs a zone's physical group (address
		// resolution, reset, future reporting) must call this rather than
		// re-deriving it, so two call sites can never independently drift apart.
		void GroupBaseForZone(unsigned int zone_id, unsigned int& channel_base,
			unsigned int& chip_base, unsigned int& die_base, unsigned int& plane_base) const noexcept;

		// NB: P1's self-closing <SSDDevice.ZNS .../> emit is replaced in P2 by
		// ZoneManager::ReportResultsInXML, which owns both geometry (via this
		// config) and dynamic state. ZNSConfig is now a value object only.

	private:
		unsigned int total_zones_;
		unsigned int zone_capacity_sectors_;
		unsigned int zone_size_sectors_;
		unsigned int max_open_resources_;
		unsigned int max_active_resources_;
		unsigned int zone_append_size_limit_kb_;
		unsigned int zone_append_size_limit_sectors_;
		// Inputs preserved for reporting.
		unsigned int stripe_channels_;
		unsigned int stripe_chips_;
		unsigned int stripe_dies_;
		unsigned int stripe_planes_;
		unsigned int blocks_per_zone_;
		// Per-dimension physical stripe-group counts and their product, derived
		// once in the constructor from the same validated geometry total_zones_
		// itself derives from (see GroupBaseForZone's own doc comment above).
		unsigned int num_channel_groups_;
		unsigned int num_chip_groups_;
		unsigned int num_die_groups_;
		unsigned int num_plane_groups_;
		unsigned int num_groups_;
	};
}

#endif // !ZNSCONFIG_H
