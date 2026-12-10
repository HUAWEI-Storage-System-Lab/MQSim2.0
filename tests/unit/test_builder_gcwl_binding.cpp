// The builder hands the GC/WL unit the configuration it was given.
//
// N-46, and Q-11 which is its seed symptom rather than a second defect.
// `StorageSubsystemBuilder` built `GCAndWLUnitPageLevel` with a positional
// argument list that stopped four parameters early.  The last argument it did
// supply, `parameters.Seed++`, therefore landed on the NEXT parameter --
// `bool dynamic_wearleveling_enabled` -- and the three after it took the
// constructor's defaults.  So:
//
//   * the configured Dynamic_Wearleveling_Enabled never reached the unit;
//   * nor did Static_Wearleveling_Enabled;
//   * nor did Static_Wearleveling_Threshold, which stayed at 100 -- the reason
//     no affordable fixture could ever reach static wear levelling;
//   * and the unit's random generator was seeded with the default 432 on EVERY
//     device, so in a multi-device configuration all backends drew their
//     garbage-collection decisions from one shared stream.
//
// The seed was not simply discarded.  Converted to bool it DECIDED dynamic wear
// levelling: pre-fix the flag is `bool(Seed_at_that_point)`, so a consumed value
// of 0 -- reachable with a configured Seed of -1 -- disabled dynamic wear
// levelling no matter what the configuration asked for.  "Masked by a matching
// default" describes the shipped configurations, not the mechanism.
//
// WHY THIS TEST READS MEMBERS DIRECTLY.  The four values are protected (and
// `RandomGenerator::seed` private), and the object under test is one the real
// builder made, so no test subclass can reach them.  This translation unit is
// compiled with -fno-access-control -- a C++ dialect option of both GCC and
// Clang, applied to this test alone through the Makefile's per-test extra-flag
// hook.  It disables the compile-time access check in this TU only; it changes
// no declaration, no layout and no production interface, so nothing had to be
// widened for the test.  `#define private public` was rejected: these headers
// pull in <list>, <queue>, <random>, <set> and <vector>, so the macro would
// reach the standard library's own headers and make this TU's view of those
// classes differ from the one every production object was compiled with.
//
// `GCAndWLUnitBase::UseStaticWearleveling()` is deliberately NOT called.  It is
// declared in the header but defined `inline` in the .cpp with no caller in that
// translation unit, so no symbol is emitted and no external caller can link --
// a separate latent defect, recorded and deferred, which this test must not
// depend on.  The member is read instead.
//
// WHAT THE TWO-DEVICE HALF PINS.  The repair changes the DESTINATION of an
// already-consumed `Seed++`, never the number or order of consumptions.  A
// page-level device consumes two: the FTL's, then the GC/WL unit's.  So the FTL
// seeds of consecutive devices must stay exactly two apart -- that assertion
// passes on BOTH source roots, which is the point of it -- while only the GC/WL
// seeds move from the shared 432 to the per-device value.
#include <iostream>
#include <string>
#include <vector>

#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "DPUDevice.h"
#include "DPUParameterSet.h"
#include "DeviceParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "GCAndWLUnitPageLevel.h"
#include "Engine.h"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER StorageSubsystemBuilder::buildSSDDevice "
	"gcwl_receives_configured_wearleveling_and_seed";

// Deliberately non-default on all four, and chosen so none can coincide with a
// constructor default: 7 is not 100, 778 is not 432, false is not true.
const int kSeed = 777;
const unsigned int kThreshold = 7;

int failures = 0;

template <class T>
bool check(bool ok, const std::string& what, T got, T want)
{
	std::cout << (ok ? "  PASS  " : "  FAIL  ") << what
	          << "  (got " << got << ", want " << want << ")" << std::endl;
	if (!ok) { ++failures; }
	return ok;
}

struct Observed { int dynamic, statik; unsigned int threshold; int gcwl_seed; int ftl_seed; };

void configureDevice()
{
	DeviceParameterSet::Seed = kSeed;
	DeviceParameterSet::Dynamic_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Threshold = kThreshold;
	DeviceParameterSet::Enabled_Preconditioning = false;
	DeviceParameterSet::Flash_Channel_Count = 1;
	DeviceParameterSet::Chip_No_Per_Channel = 1;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = 1;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = 2;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = 64;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = 64;
}

std::vector<StreamParameterSet> oneStream()
{
	static flash_channel_ID_type ch[1] = { 0 };
	static flash_chip_ID_type    cp[1] = { 0 };
	static flash_die_ID_type     di[1] = { 0 };
	static flash_plane_ID_type   pl[2] = { 0, 1 };
	StreamParameterSet s;
	s.Initial_Occupancy_Percentage = 0;
	s.Channel_IDs = ch; s.Channel_No = 1;
	s.Chip_IDs = cp;    s.Chip_No = 1;
	s.Die_IDs = di;     s.Die_No = 1;
	s.Plane_IDs = pl;   s.Plane_No = 2;
	return std::vector<StreamParameterSet>{ s };
}

// Reads the four values out of the unit the real builder constructed.
Observed observe(SSDDevice* device)
{
	SSD_Components::FTL* ftl = dynamic_cast<SSD_Components::FTL*>(device->GetFirmware());
	SSD_Components::GCAndWLUnitBase* gcwl = ftl->GC_and_WL_Unit;
	Observed o;
	o.dynamic   = gcwl->dynamic_wearleveling_enabled ? 1 : 0;
	o.statik    = gcwl->static_wearleveling_enabled ? 1 : 0;
	o.threshold = gcwl->static_wearleveling_threshold;
	o.gcwl_seed = gcwl->random_generator.seed;
	o.ftl_seed  = ftl->preconditioning_seed;
	return o;
}

void report(const char* label, const Observed& o)
{
	std::cout << "  " << label << ": ftl_seed=" << o.ftl_seed
	          << " dynamic=" << o.dynamic << " static=" << o.statik
	          << " threshold=" << o.threshold << " gcwl_seed=" << o.gcwl_seed << std::endl;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- A.  One device, through the public entry point. --------------------
	configureDevice();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();
	StorageSubsystemParameterSet single_params;
	SSDDevice* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&single_params, oneStream()));
	if (device == nullptr) {
		std::cout << "  FAIL  the builder did not return an SSDDevice" << std::endl;
		std::cout << "RESULT: FAIL" << std::endl;
		return 1;
	}
	const Observed one = observe(device);
	report("one device", one);

	check(one.ftl_seed == kSeed,
		"A1: the FTL receives the configured seed", one.ftl_seed, kSeed);
	check(one.dynamic == 0,
		"A2: the constructed dynamic wear-levelling flag is the configured one", one.dynamic, 0);
	check(one.statik == 0,
		"A3: the constructed static wear-levelling flag is the configured one", one.statik, 0);
	check(one.threshold == kThreshold,
		"A4: the constructed static wear-levelling threshold is the configured one",
		one.threshold, kThreshold);
	check(one.gcwl_seed == kSeed + 1,
		"A5: the GC/WL unit is seeded with the value consumed at its own call site",
		one.gcwl_seed, kSeed + 1);
	check(one.gcwl_seed != 432,
		"A6: and not with the constructor's default 432", one.gcwl_seed == 432 ? 432 : 0, 0);

	// ---- B.  Two devices, through the real multi-device path. ---------------
	configureDevice();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::JBOF;
	StorageSubsystemParameterSet::SSD_Device_Count = 2;
	Simulator->Reset();
	StorageSubsystemParameterSet jbof_params;
	StorageSubsystem* subsystem =
		StorageSubsystemBuilder::BuildStorageSubsystem(&jbof_params, oneStream());
	SplitFTLComponents::DPUDevice* dpu =
		dynamic_cast<SplitFTLComponents::DPUDevice*>(subsystem);
	if (dpu == nullptr || dpu->backend_ssds_ == nullptr) {
		std::cout << "  FAIL  the multi-device path produced no backend devices" << std::endl;
		std::cout << "RESULT: FAIL" << std::endl;
		return 1;
	}
	const Observed d0 = observe(dpu->backend_ssds_[0]);
	const Observed d1 = observe(dpu->backend_ssds_[1]);
	report("device 0", d0);
	report("device 1", d1);

	// B1 and B2 hold on BOTH source roots: they pin the consumption order the
	// repair must not disturb.
	check(d0.ftl_seed == kSeed,
		"B1: device 0's FTL seed is the configured seed", d0.ftl_seed, kSeed);
	check(d1.ftl_seed - d0.ftl_seed == 2,
		"B2: consecutive FTL seeds are exactly two apart -- one increment is still "
		"consumed at the GC/WL call", d1.ftl_seed - d0.ftl_seed, 2);

	// B3..B5 are what the repair changes.
	check(d0.gcwl_seed == kSeed + 1,
		"B3: device 0's GC/WL seed is the seed consumed for it", d0.gcwl_seed, kSeed + 1);
	check(d1.gcwl_seed == kSeed + 3,
		"B4: device 1's GC/WL seed is the seed consumed for it", d1.gcwl_seed, kSeed + 3);
	check(d0.gcwl_seed != d1.gcwl_seed,
		"B5: the two backends no longer share one garbage-collection random stream",
		d0.gcwl_seed == d1.gcwl_seed ? 1 : 0, 0);
	check(d0.dynamic == 0 && d1.dynamic == 0 && d0.statik == 0 && d1.statik == 0
		&& d0.threshold == kThreshold && d1.threshold == kThreshold,
		"B6: every backend receives the configured wear-levelling settings",
		(d0.threshold == kThreshold && d1.threshold == kThreshold) ? 1 : 0, 1);

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
