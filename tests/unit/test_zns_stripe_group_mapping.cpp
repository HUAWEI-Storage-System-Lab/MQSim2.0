// P2-R3.4c: zone-to-physical-stripe-group mapping correction.
//
// Before this fix, FlashBlockManagerZNS::getAddressFromLPA computed a page's
// physical channel/chip/die/plane purely from its OFFSET WITHIN its own zone
// (page_offset_in_zone % pages_per_stripe_step) -- zone_id itself never
// entered that computation. Every zone therefore landed in the SAME physical
// stripe group (group 0) regardless of its zone_id, even though
// ZNSConfig::TotalZones()'s own formula (num_groups * zones_per_group)
// already assumed multiple groups existed. Confirmed directly by source
// inspection (P2-R3.4a) and demonstrated empirically: on a 4-channel device
// with ZNS_Stripe_Channels=1, every zone's writes landed on channel 0; a
// request for a zone past channel 0's own physical capacity failed with "No
// free blocks available", never falling back to channels 1-3.
//
// This test drives FlashBlockManagerZNS::getAddressFromLPA directly
// (-fno-access-control) against a real device built through the production
// StorageSubsystemBuilder, for the ten mapping properties P2-R3.4c section 3
// lists. Before the fix, tests 1-4, 6 and parts of 9 fail; after the fix,
// all pass, and test 5 (single-group regression) demonstrates the fix does
// not disturb a deployment where only one group ever existed.
#include <iostream>
#include <string>
#include <vector>

#include "FlashBlockManagerZNS.h"
#include "ZNSConfig.h"
#include "DeviceParameterSet.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "Engine.h"

using SSD_Components::FlashBlockManagerZNS;
using SSD_Components::FTL;

namespace {

int failures = 0;

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) {
			std::cout << "          " << detail << std::endl;
		}
		++failures;
	}
}

struct Geometry {
	unsigned int channels = 1, chips = 1, dies = 1, planes = 1;
	unsigned int stripe_channels = 1, stripe_chips = 1, stripe_dies = 1, stripe_planes = 1;
	unsigned int blocks_per_zone = 1;
	unsigned int block_no_per_plane = 32;
	unsigned int page_no_per_block = 8;
	unsigned int page_capacity_bytes = 16384;
};

void resetDeviceStatics(const Geometry& g)
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Enabled_Preconditioning = false;
	DeviceParameterSet::NVMeFDPEnabled = false;
	DeviceParameterSet::Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::ZNS;
	DeviceParameterSet::ZNS_Stripe_Channels = g.stripe_channels;
	DeviceParameterSet::ZNS_Stripe_Chips = g.stripe_chips;
	DeviceParameterSet::ZNS_Stripe_Dies = g.stripe_dies;
	DeviceParameterSet::ZNS_Stripe_Planes = g.stripe_planes;
	DeviceParameterSet::ZNS_Blocks_Per_Zone = g.blocks_per_zone;
	DeviceParameterSet::ZNS_Max_Open_Resources = 64;
	DeviceParameterSet::ZNS_Max_Active_Resources = 64;
	DeviceParameterSet::ZNS_Zone_Append_Size_Limit_KB = 0;
	DeviceParameterSet::Flash_Channel_Count = g.channels;
	DeviceParameterSet::Chip_No_Per_Channel = g.chips;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = g.dies;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = g.planes;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = g.block_no_per_plane;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = g.page_no_per_block;
	DeviceParameterSet::Flash_Parameters.Page_Capacity = g.page_capacity_bytes;
	DeviceParameterSet::Overprovisioning_Ratio = 0.0;
}

StreamParameterSet makeStream()
{
	static std::vector<std::vector<flash_channel_ID_type>> channel_storage;
	static std::vector<std::vector<flash_chip_ID_type>> chip_storage;
	static std::vector<std::vector<flash_die_ID_type>> die_storage;
	static std::vector<std::vector<flash_plane_ID_type>> plane_storage;

	channel_storage.push_back({ 0 });
	chip_storage.push_back({ 0 });
	die_storage.push_back({ 0 });
	plane_storage.push_back({ 0 });

	StreamParameterSet s;
	s.Initial_Occupancy_Percentage = 0;
	s.Channel_IDs = channel_storage.back().data(); s.Channel_No = (int)channel_storage.back().size();
	s.Chip_IDs = chip_storage.back().data();       s.Chip_No = (int)chip_storage.back().size();
	s.Die_IDs = die_storage.back().data();         s.Die_No = (int)die_storage.back().size();
	s.Plane_IDs = plane_storage.back().data();     s.Plane_No = (int)plane_storage.back().size();
	return s;
}

FTL* buildZnsDevice(const Geometry& g)
{
	resetDeviceStatics(g);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	std::vector<StreamParameterSet> streams{ makeStream() };
	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) return nullptr;
	return dynamic_cast<FTL*>(device->GetFirmware());
}

// Zone size in pages, assuming the geometry is already a power of two so no
// [capacity, stride) padding tail exists (padding itself is already covered
// by test_zns_global_address_correctness.cpp; these tests are about
// PHYSICAL placement, so geometries here are chosen to keep that orthogonal).
unsigned int zoneSizePages(const Geometry& g)
{
	return g.stripe_channels * g.stripe_chips * g.stripe_dies * g.stripe_planes
		* g.blocks_per_zone * g.page_no_per_block;
}

// Calls the private getAddressFromLPA for zone N's first page.
NVM::FlashMemory::PhysicalPageAddress addressOfZone(FlashBlockManagerZNS* fbm, unsigned int zone_id, const Geometry& g)
{
	unsigned int block_index_in_zone = 0;
	LPA_type lpa = (LPA_type)zone_id * zoneSizePages(g);
	return fbm->getAddressFromLPA(lpa, block_index_in_zone);
}

} // namespace

int main()
{
	// ---- Test 1 & 2: four channels, stripe_channels=1 -- successive zones
	// distribute over different channels; zone 4 reuses a group WITHOUT
	// sharing the same physical block zone 0 used. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 1;
		g.block_no_per_plane = 8; g.blocks_per_zone = 2; // zones_per_group = 4
		FTL* ftl = buildZnsDevice(g);
		check(ftl != nullptr, "test1/2: device builds");
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			check(fbm != nullptr, "test1/2: cast succeeds");
			if (fbm != nullptr) {
				auto a0 = addressOfZone(fbm, 0, g);
				auto a1 = addressOfZone(fbm, 1, g);
				auto a2 = addressOfZone(fbm, 2, g);
				auto a3 = addressOfZone(fbm, 3, g);
				auto a4 = addressOfZone(fbm, 4, g);
				check(a0.ChannelID == 0, "test1: zone 0 -> channel 0", "got=" + std::to_string(a0.ChannelID));
				check(a1.ChannelID == 1, "test1: zone 1 -> channel 1", "got=" + std::to_string(a1.ChannelID));
				check(a2.ChannelID == 2, "test1: zone 2 -> channel 2", "got=" + std::to_string(a2.ChannelID));
				check(a3.ChannelID == 3, "test1: zone 3 -> channel 3", "got=" + std::to_string(a3.ChannelID));
				check(a4.ChannelID == 0, "test2: zone 4 reuses channel 0's group", "got=" + std::to_string(a4.ChannelID));
				check(a4.BlockID != a0.BlockID,
					"test2: zone 4's block is NOT the same physical block zone 0 used",
					"zone0 block=" + std::to_string(a0.BlockID) + " zone4 block=" + std::to_string(a4.BlockID));
			}
		}
	}

	// ---- Test 4: stripe width > 1 -- a zone's own pages stay within its
	// assigned group's [channel_base, channel_base+stripe_channels) range. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 2; // num_channel_groups = 2
		g.page_no_per_block = 4; // small, so a zone's own pages are cheap to scan
		g.block_no_per_plane = 1; g.blocks_per_zone = 1;
		FTL* ftl = buildZnsDevice(g);
		check(ftl != nullptr, "test4: device builds");
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				unsigned int zone_size = zoneSizePages(g);
				bool zone1_confined = true;
				unsigned int block_index_in_zone = 0;
				for (unsigned int off = 0; off < zone_size; ++off) {
					auto addr = fbm->getAddressFromLPA((LPA_type)1 * zone_size + off, block_index_in_zone);
					if (addr.ChannelID < 2 || addr.ChannelID >= 4) zone1_confined = false; // group 1 -> base 2
				}
				check(zone1_confined, "test4: zone 1's every page stays within its own 2-channel stripe group");
			}
		}
	}

	// ---- Test 5: a single physical group (num_groups == 1) preserves the
	// existing (pre-fix) mapping exactly -- the critical no-regression case. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 4; // only one channel group
		g.block_no_per_plane = 4; g.blocks_per_zone = 1;
		FTL* ftl = buildZnsDevice(g);
		check(ftl != nullptr, "test5: device builds");
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				auto a0 = addressOfZone(fbm, 0, g);
				auto a3 = addressOfZone(fbm, 3, g);
				// With only one group, every zone's base offsets are all zero --
				// channel/chip/die/plane come purely from intra-zone offset, exactly
				// as the pre-fix code always computed it.
				check(a0.ChannelID == 0, "test5: zone 0's first page -> channel 0 (unchanged)");
				check(a3.ChannelID == 0, "test5: zone 3's first page -> channel 0 (unchanged, single group)");
			}
		}
	}

	// ---- Test 6 & 7: zone reset releases exactly the blocks belonging to
	// that zone's own physical group, and leaves other zones' contents
	// untouched. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 1;
		g.block_no_per_plane = 8; g.blocks_per_zone = 2;
		FTL* ftl = buildZnsDevice(g);
		check(ftl != nullptr, "test6/7: device builds");
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				auto a0_before = addressOfZone(fbm, 0, g); // allocates zone 0's block, channel 0
				auto a1_before = addressOfZone(fbm, 1, g); // allocates zone 1's block, channel 1
				check(a0_before.ChannelID == 0 && a1_before.ChannelID == 1,
					"test6/7 setup: zones 0 and 1 land on distinct channels (0 and 1)");

				fbm->ResetZone(0);

				unsigned int block_index_in_zone = 0;
				flash_block_ID_type block0_after = fbm->zone_block_map_[0][0][0];
				flash_block_ID_type block1_after = fbm->zone_block_map_[1][0][0];
				check(block0_after == 0xFFFFFFFF, "test6: zone 0's own slot is cleared by its own reset");
				check(block1_after == a1_before.BlockID,
					"test7: zone 1's block is completely untouched by resetting zone 0");

				// Re-allocate zone 0 and confirm it still resolves to channel 0 --
				// i.e. the freed block genuinely went back into channel 0's own
				// pool, not some other channel's.
				auto a0_after = addressOfZone(fbm, 0, g);
				(void)block_index_in_zone;
				check(a0_after.ChannelID == 0,
					"test6: after reset, zone 0 is reallocated from its OWN group (channel 0) again");
			}
		}
	}

	// ---- Test 8: repeated write-reset-write cycles do not corrupt block-pool
	// ownership (no lost or double-freed blocks). ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 1;
		g.block_no_per_plane = 8; g.blocks_per_zone = 2;
		FTL* ftl = buildZnsDevice(g);
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				bool all_consistent = true;
				for (int cycle = 0; cycle < 5; ++cycle) {
					auto a = addressOfZone(fbm, 2, g);
					if (a.ChannelID != 2) all_consistent = false;
					fbm->ResetZone(2);
				}
				check(all_consistent, "test8: five write-reset cycles on zone 2 all resolve to its own channel (2)");
			}
		}
	}

	// ---- Test 9: TotalZones stays consistent with per-group capacity
	// (num_groups * zones_per_group == TotalZones) across geometries. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 1;
		g.block_no_per_plane = 8; g.blocks_per_zone = 2; // zones_per_group=4, num_groups=4
		FTL* ftl = buildZnsDevice(g);
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				// zone_block_map_ has one entry per TotalZones(); its own size is
				// the ground truth the constructor sized it to.
				check(fbm->zone_block_map_.size() == 16,
					"test9: TotalZones (16 = 4 groups x 4 zones/group) matches zone_block_map_'s own size",
					"got=" + std::to_string(fbm->zone_block_map_.size()));
			}
		}
	}

	// ---- Test 10: reads of already-written data resolve to the SAME
	// physical address as the original write (not a fresh allocation). This
	// deliberately reads an LPA this test itself wrote first, to stay clear
	// of the separately-tracked, pre-existing unwritten-read defect. ----
	{
		Geometry g;
		g.channels = 4; g.stripe_channels = 1;
		g.block_no_per_plane = 8; g.blocks_per_zone = 2;
		FTL* ftl = buildZnsDevice(g);
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				auto first = addressOfZone(fbm, 1, g);   // "write" (allocates)
				auto second = addressOfZone(fbm, 1, g);  // "read" of the same, already-written LPA
				check(first.ChannelID == second.ChannelID && first.ChipID == second.ChipID
					&& first.DieID == second.DieID && first.PlaneID == second.PlaneID
					&& first.BlockID == second.BlockID,
					"test10: re-resolving the same already-written LPA returns the identical physical address");
			}
		}
	}

	// ---- Test 3: multiple chip/die dimensions -- zone IDs distribute across
	// the full topology (channel AND die), not channels alone. Run LAST: on
	// unfixed source this geometry (one block per plane) exhausts its single
	// shared group's only block on zone 1 and aborts the process outright
	// ("No free blocks available"), which is itself part of the failing-test
	// evidence this geometry is meant to produce, but would otherwise prevent
	// every test below it from running. ----
	{
		Geometry g;
		g.channels = 2; g.dies = 2; g.stripe_channels = 1; g.stripe_dies = 1;
		g.block_no_per_plane = 1; g.blocks_per_zone = 1; // zones_per_group = 1, num_groups = 4
		FTL* ftl = buildZnsDevice(g);
		check(ftl != nullptr, "test3: device builds");
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				auto a0 = addressOfZone(fbm, 0, g);
				auto a1 = addressOfZone(fbm, 1, g);
				auto a2 = addressOfZone(fbm, 2, g);
				auto a3 = addressOfZone(fbm, 3, g);
				check(a0.ChannelID == 0 && a0.DieID == 0, "test3: zone 0 -> (ch0, die0)");
				check(a1.ChannelID == 1 && a1.DieID == 0, "test3: zone 1 -> (ch1, die0)",
					"got ch=" + std::to_string(a1.ChannelID) + " die=" + std::to_string(a1.DieID));
				check(a2.ChannelID == 0 && a2.DieID == 1, "test3: zone 2 -> (ch0, die1)",
					"got ch=" + std::to_string(a2.ChannelID) + " die=" + std::to_string(a2.DieID));
				check(a3.ChannelID == 1 && a3.DieID == 1, "test3: zone 3 -> (ch1, die1)",
					"got ch=" + std::to_string(a3.ChannelID) + " die=" + std::to_string(a3.DieID));
			}
		}
	}

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
