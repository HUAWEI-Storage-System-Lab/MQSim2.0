// Focused linked test: an address mapping unit's geometry is its own device's.
//
// Every quantity that sizes a mapping domain - how many physical pages a flow
// has on this device, how many logical pages it may address, what share of each
// plane belongs to it - used to come from
// `Utils::LogicalAddressPartitioningUnit`, whose entire state was class-static.
// `StorageSubsystemBuilder::buildSSDDevice` calls it once per device, inside the
// loop over `SSD_Device_Count`, and the call returns immediately if it has
// already run.  So the first device built decided the partitioning and every
// later device's mapping unit read *its* geometry.
//
// Measured on the parent commit, with two mapping units alive at once - one of a
// 4-channel device, one of an 8-channel device:
//
//     order: A(4 channels) then B(8 channels)
//       A.GetAvailableLogicalPageNo(0) = 58983
//       B.GetAvailableLogicalPageNo(0) = 58983     <- B reports A's capacity
//     order: B(8 channels) then A(4 channels)
//       A.GetAvailableLogicalPageNo(0) = 117965    <- A reports B's capacity
//       B.GetAvailableLogicalPageNo(0) = 117965
//
// Each device now owns a `Utils::LogicalAddressPartition` built from its own
// geometry and its own stream-to-plane assignment, and its mapping unit holds
// that one.  What this test asserts is the property those numbers violate: a
// mapping unit's answers depend on its own device and on nothing else - not on
// which devices exist, not on the order they were built in, and not on whether
// they still exist.
//
// The mapping units are built the way `buildSSDDevice` builds them, and read
// through `GetAvailableLogicalPageNo`, which is the production accessor the FTL
// uses.

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "Stats.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using Utils::LogicalAddressPartition;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel address_partition_is_per_device";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Two devices that differ only in channel count, so a wrong answer is a wrong
// capacity rather than a wrong shape.  Everything else is the smallest geometry
// a mapping unit will build.
const unsigned int kStreams = 1, kChips = 1, kDies = 1, kPlanes = 2;
const unsigned int kBlocks = 64, kPages = 128, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;

const unsigned int kSmallChannels = 4;
const unsigned int kLargeChannels = 8;

// Every flow is assigned every channel/chip/die/plane of its own device, which
// is what the builder does when a flow names no explicit subset.
std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int streams, unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	for (unsigned int s = 0; s < streams; s++) {
		std::vector<flash_channel_ID_type> one;
		for (unsigned int i = 0; i < count; i++) {
			one.push_back((flash_channel_ID_type)i);
		}
		out.push_back(one);
	}
	return out;
}

LogicalAddressPartition partitionFor(unsigned int channels)
{
	return LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
		channels, kChips, kDies, kPlanes,
		assignAll(kStreams, channels), assignAll(kStreams, kChips),
		assignAll(kStreams, kDies), assignAll(kStreams, kPlanes),
		kBlocks, kPages, kSectorsPerPage, kOverprovisioning);
}

// One device's counters have to outlive its mapping unit, as the SSDDevice's do.
std::vector<std::unique_ptr<DeviceStats>> stats_pool;

DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

// A mapping unit built the way buildSSDDevice builds one, for a device of the
// given channel count.
AddressMappingUnitPageLevel* makeUnit(const std::string& id, unsigned int channels)
{
	return new AddressMappingUnitPageLevel(id, /*ftl*/ nullptr, /*phy*/ nullptr,
		/*block manager*/ nullptr, /*ideal mapping table*/ false,
		/*cmt_capacity_in_byte*/ 1024 * 1024, Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
		channels, kChips, kDies, kPlanes,
		assignAll(kStreams, channels), assignAll(kStreams, kChips),
		assignAll(kStreams, kDies), assignAll(kStreams, kPlanes),
		kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE, kOverprovisioning,
		/*fdpEnabled*/ false, newDeviceStats(), partitionFor(channels));
}

// What a device of this geometry reports when it is the only one in the process.
// That is the definition of "its own geometry" used throughout: measured from a
// lone unit rather than recomputed here, so the test restates none of the
// mapping unit's arithmetic and cannot drift from it.
LHA_type aloneReports(unsigned int channels)
{
	std::unique_ptr<AddressMappingUnitPageLevel> alone(makeUnit("amu.alone", channels));
	return alone->GetAvailableLogicalPageNo(0);
}

LHA_type small_alone = 0;
LHA_type large_alone = 0;

LHA_type expectedLogicalPages(unsigned int channels)
{
	return channels == kSmallChannels ? small_alone : large_alone;
}

void checkUnitMatchesItsOwnGeometry(AddressMappingUnitPageLevel& unit, unsigned int channels,
	const std::string& label)
{
	const LHA_type expected = expectedLogicalPages(channels);
	const LHA_type actual = unit.GetAvailableLogicalPageNo(0);
	check(actual == expected,
	      label + ": a " + std::to_string(channels) + "-channel device reports its own "
	      + std::to_string(expected) + " logical pages (reported " + std::to_string(actual) + ")");
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A. one device alone --------------------------------------------------
	//
	// Measured first, each with nothing else in the process, and used as the
	// reference for every case below.
	small_alone = aloneReports(kSmallChannels);
	large_alone = aloneReports(kLargeChannels);
	check(small_alone > 0 && large_alone > 0,
	      "a lone device reports a capacity at all (" + std::to_string(small_alone)
	      + " and " + std::to_string(large_alone) + " logical pages)");
	check(small_alone != large_alone,
	      "the two geometries give different capacities, so a shared one is visible");
	// Twice the channels is twice the flash, to within the one page that rounding
	// a partial page up, per plane, can cost.
	check(large_alone <= 2 * small_alone && large_alone + 2 >= 2 * small_alone,
	      "twice the channels is twice the logical pages (" + std::to_string(small_alone)
	      + " against " + std::to_string(large_alone) + ")");

	// And a second lone measurement agrees with the first, so the reference is
	// not itself a function of how many units have been built before it.
	check(aloneReports(kSmallChannels) == small_alone,
	      "a second lone device of the same geometry reports the same capacity");

	// --- B. two devices, same geometry ---------------------------------------
	{
		std::unique_ptr<AddressMappingUnitPageLevel> a(makeUnit("amu.same.a", kSmallChannels));
		std::unique_ptr<AddressMappingUnitPageLevel> b(makeUnit("amu.same.b", kSmallChannels));
		checkUnitMatchesItsOwnGeometry(*a, kSmallChannels, "same geometry A");
		checkUnitMatchesItsOwnGeometry(*b, kSmallChannels, "same geometry B");
		check(a->GetAvailableLogicalPageNo(0) == b->GetAvailableLogicalPageNo(0),
		      "two devices of the same geometry agree, as they always did");
	}

	// --- C/D. different geometry, both construction orders --------------------
	{
		std::unique_ptr<AddressMappingUnitPageLevel> small(makeUnit("amu.sl.small", kSmallChannels));
		const LHA_type before = small->GetAvailableLogicalPageNo(0);
		std::unique_ptr<AddressMappingUnitPageLevel> large(makeUnit("amu.sl.large", kLargeChannels));
		check(small->GetAvailableLogicalPageNo(0) == before,
		      "small-then-large: the small device's answer is unchanged by the large one being built");
		checkUnitMatchesItsOwnGeometry(*small, kSmallChannels, "small-then-large: the small device");
		checkUnitMatchesItsOwnGeometry(*large, kLargeChannels, "small-then-large: the large device");
	}
	{
		std::unique_ptr<AddressMappingUnitPageLevel> large(makeUnit("amu.ls.large", kLargeChannels));
		const LHA_type before = large->GetAvailableLogicalPageNo(0);
		std::unique_ptr<AddressMappingUnitPageLevel> small(makeUnit("amu.ls.small", kSmallChannels));
		check(large->GetAvailableLogicalPageNo(0) == before,
		      "large-then-small: the large device's answer is unchanged by the small one being built");
		checkUnitMatchesItsOwnGeometry(*large, kLargeChannels, "large-then-small: the large device");
		checkUnitMatchesItsOwnGeometry(*small, kSmallChannels, "large-then-small: the small device");
	}

	// --- E. destruction order -------------------------------------------------
	{
		std::unique_ptr<AddressMappingUnitPageLevel> small(makeUnit("amu.d1.small", kSmallChannels));
		std::unique_ptr<AddressMappingUnitPageLevel> large(makeUnit("amu.d1.large", kLargeChannels));
		small.reset();
		checkUnitMatchesItsOwnGeometry(*large, kLargeChannels, "the large device survives the small one");
	}
	{
		std::unique_ptr<AddressMappingUnitPageLevel> small(makeUnit("amu.d2.small", kSmallChannels));
		std::unique_ptr<AddressMappingUnitPageLevel> large(makeUnit("amu.d2.large", kLargeChannels));
		large.reset();
		checkUnitMatchesItsOwnGeometry(*small, kSmallChannels, "the small device survives the large one");
	}

	// --- F. boundary planes, and the per-plane share --------------------------
	//
	// The first and the last plane of each device's own geometry.  A device's
	// last plane is the one a smaller device does not have at all, so a partition
	// answering for the wrong device is answering about a plane that is not there.
	{
		const LogicalAddressPartition small = partitionFor(kSmallChannels);
		const LogicalAddressPartition large = partitionFor(kLargeChannels);

		check(small.GetShareOfPhyscialPagesInPlane(0, 0, 0, 0) == 1.0,
		      "the only flow owns all of the first plane of the small device");
		check(small.GetShareOfPhyscialPagesInPlane(kSmallChannels - 1, 0, 0, kPlanes - 1) == 1.0,
		      "and all of its last plane");
		check(large.GetShareOfPhyscialPagesInPlane(kLargeChannels - 1, 0, 0, kPlanes - 1) == 1.0,
		      "the large device answers for its own last plane, which the small device does not have");

		check(small.StartLhaAvailableToFlow(0) == 0 && large.StartLhaAvailableToFlow(0) == 0,
		      "each device's flow starts at its own first logical address");
		check(small.EndLhaAvailableToFlow(0) != large.EndLhaAvailableToFlow(0),
		      "and ends at its own last one (" + std::to_string(small.EndLhaAvailableToFlow(0))
		      + " against " + std::to_string(large.EndLhaAvailableToFlow(0)) + ")");
		check(small.PDACountAllocateToFlow(0) * 2 == large.PDACountAllocateToFlow(0),
		      "twice the channels is twice the physical pages ("
		      + std::to_string(small.PDACountAllocateToFlow(0)) + " and "
		      + std::to_string(large.PDACountAllocateToFlow(0)) + ")");
	}

	// --- Two flows sharing planes: the share is per device, not per process ---
	{
		const unsigned int streams = 2;
		const LogicalAddressPartition shared(HostInterface_Types::NVME, streams,
			kSmallChannels, kChips, kDies, kPlanes,
			assignAll(streams, kSmallChannels), assignAll(streams, kChips),
			assignAll(streams, kDies), assignAll(streams, kPlanes),
			kBlocks, kPages, kSectorsPerPage, kOverprovisioning);
		check(shared.GetShareOfPhyscialPagesInPlane(0, 0, 0, 0) == 0.5,
		      "two flows assigned the same plane get half of it each");
		const LogicalAddressPartition sole = partitionFor(kSmallChannels);
		check(sole.GetShareOfPhyscialPagesInPlane(0, 0, 0, 0) == 1.0,
		      "and a device with one flow still owns all of its own plane");
	}

	// --- G. six devices of mixed geometry, all alive at once ------------------
	{
		std::vector<std::unique_ptr<AddressMappingUnitPageLevel>> units;
		std::vector<unsigned int> channels;
		for (unsigned int i = 0; i < 6; i++) {
			const unsigned int ch = (i % 2 == 0) ? kSmallChannels : kLargeChannels;
			units.emplace_back(makeUnit("amu.multi." + std::to_string(i), ch));
			channels.push_back(ch);
		}
		for (unsigned int i = 0; i < units.size(); i++) {
			checkUnitMatchesItsOwnGeometry(*units[i], channels[i],
			                               "device " + std::to_string(i) + " of six");
		}
	}

	std::cout << "  small_channels=" << kSmallChannels << " logical_pages=" << small_alone
	          << "  large_channels=" << kLargeChannels << " logical_pages=" << large_alone
	          << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
