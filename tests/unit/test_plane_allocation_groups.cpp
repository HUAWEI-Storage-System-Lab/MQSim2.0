// Focused linked test: every plane must know how many write frontiers it has.
//
// PlaneBookKeepingType::AllocationGroupCount is the length of the three
// write-frontier arrays, Data_wf, GC_wf and Translation_wf.  Garbage collection
// reads it in GCAndWLUnitBase::isSafeGcWlCandidate, both to reject a count of
// zero as an unset field and to bound the loop that checks whether a candidate
// block is currently a write frontier.
//
// Only the FDP block manager ever assigned it.  The multi-stream manager - the
// one every non-FDP configuration builds, including the whole SplitFTL
// validation path - allocated all three arrays and left the count
// uninitialised.  Garbage collection therefore read indeterminate memory: runs
// short enough never to collect looked fine, and a long write-heavy run aborted
// with "Invalid condition in the plane book keeping class. The number of
// allocation groups is not set." at whatever point collection first reached a
// plane whose count happened to read zero.  When it happened to read a nonzero
// value instead, the loop indexed the frontier arrays past their end.
//
// This test builds the multi-stream manager and asserts the count matches what
// it actually allocated, for every plane rather than one sample: the field is
// per plane and is assigned per plane, so a manager that sets it for only some
// planes must fail here.  It also asserts that a bare plane record already
// carries a defined count, which is what stops an unassigning manager from
// leaving garbage behind - the case ZNS relies on, since it keeps no frontiers
// at all.  It is a unit test rather than a long simulation
// because the defect is an uninitialised read, whose end-to-end symptom depends
// on what the allocator happened to return; the invariant itself is exact.

#include <iostream>
#include <string>

#include "FlashBlockManagerBase.h"
#include "FlashBlockManagerMultiStream.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"

using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::PlaneBookKeepingType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER PlaneBookKeepingType allocation_group_count_is_set";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// Small but not degenerate: more than one of every dimension, so a manager that
// initialised only the first plane of the first die is caught.
const unsigned int kChannels = 2;
const unsigned int kChipsPerChannel = 2;
const unsigned int kDiesPerChip = 2;
const unsigned int kPlanesPerDie = 4;
// Each stream takes a data, a GC and a translation frontier, so a plane needs
// at least three blocks per stream before the free pool runs dry.
const unsigned int kBlocksPerPlane = 32;
const unsigned int kPagesPerBlock = 16;
const unsigned int kStreams = 3;
const unsigned int kMaxEraseCount = 1000;

// Walks every plane and reports how many disagreed with the expected count.
template <typename Manager>
unsigned int planesDisagreeing(Manager& manager, unsigned int expected)
{
	unsigned int wrong = 0;
	for (unsigned int channel = 0; channel < kChannels; channel++) {
		for (unsigned int chip = 0; chip < kChipsPerChannel; chip++) {
			for (unsigned int die = 0; die < kDiesPerChip; die++) {
				for (unsigned int plane = 0; plane < kPlanesPerDie; plane++) {
					NVM::FlashMemory::PhysicalPageAddress address;
					address.ChannelID = channel;
					address.ChipID = chip;
					address.DieID = die;
					address.PlaneID = plane;
					const PlaneBookKeepingType* record = manager.GetPlaneBookkeepingEntry(address);
					if (record == nullptr || record->AllocationGroupCount != expected) {
						wrong++;
					}
				}
			}
		}
	}
	return wrong;
}

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	const unsigned int planes = kChannels * kChipsPerChannel * kDiesPerChip * kPlanesPerDie;

	// Multi-stream: one write frontier per concurrent stream, which is exactly
	// the length it allocates for Data_wf, GC_wf and Translation_wf.
	{
		FlashBlockManagerMultiStream manager(
			/*gc_and_wl_unit*/ nullptr, kMaxEraseCount, kStreams,
			kChannels, kChipsPerChannel, kDiesPerChip, kPlanesPerDie,
			kBlocksPerPlane, kPagesPerBlock);
		const unsigned int wrong = planesDisagreeing(manager, kStreams);
		check(wrong == 0,
		      "multi-stream: every one of " + std::to_string(planes)
		      + " planes reports " + std::to_string(kStreams)
		      + " allocation groups (" + std::to_string(wrong) + " disagreed)");
	}

	// A freshly constructed record must already carry a defined count, so a
	// manager that never assigns it cannot leave garbage behind for garbage
	// collection to read.  ZNS is the case that relies on this: it keeps no write
	// frontiers, so zero is its real answer rather than an unset field.
	{
		PlaneBookKeepingType record;
		check(record.AllocationGroupCount == 0,
		      "a plane record starts with a defined allocation-group count of zero");
	}

	std::cout << "  planes_checked=" << planes
	          << " multistream_expected=" << kStreams << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
