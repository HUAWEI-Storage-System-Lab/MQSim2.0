// Configured seed isolation from subsystem construction state.
//
// WHAT WAS ORIGINALLY BROKEN.  `DeviceParameterSet::Seed` is a
// process-lifetime static, deliberately post-incremented once per device
// within a single `StorageSubsystemBuilder::BuildStorageSubsystem` call
// (buildSSDDevice's FTL and GC/WL construction each consume one increment)
// so that multiple backends built in the SAME call get distinct RNG
// streams (established, intentional per-DEVICE behaviour). Nothing reset
// `Seed` between SEPARATE calls, so a workload's repeated, nominally
// identical scenarios silently built each one starting from wherever the
// PREVIOUS scenario's consumption left `Seed` -- ten identical repeated
// scenarios produced ten different `Physical_Configuration_Provenance`
// digests for what should have been one unchanged configuration repeated
// ten times.
//
// WHAT A FIRST ATTEMPT AT A FIX GOT WRONG.  That correction captured
// whatever `Seed` held on this process's FIRST call and force-restored
// that value on every later call -- which fixes the repeated-scenario
// case, but cannot distinguish it from a caller INTENTIONALLY
// reconfiguring `Seed` between two calls in the same process: an entry
// gate demonstrated, via this exact `BuildStorageSubsystem` interface,
// that a second call configured with seed 900 after a first call
// configured with seed 500 silently got seed 500 again -- the configured
// value was overridden, not merely the drift fixed.
//
// THE CORRECTION.  Separate the two responsibilities
// `DeviceParameterSet::Seed` was overloaded with: the CONFIGURED seed (what
// the caller set, via XML or directly) is read, never written, by
// `BuildStorageSubsystem`. A plain local, `seed_cursor`, is initialized
// from it at the top of each call and threaded BY REFERENCE through
// `buildSSDDevice`/`buildDpuStorageSubsystem`, which now increment
// `seed_cursor` instead of `parameters.Seed`/`DeviceParameterSet::Seed`
// directly. Nothing durable is written by any call, so nothing needs to be
// "captured" or "restored" between calls -- the ambiguity the first
// attempt could not resolve does not arise in the first place. The static
// capture/restore mechanism the first attempt introduced is removed
// entirely.
//
// WHAT THIS FILE PINS (section 8's lettering):
//   A  Repeated identical construction (same configured seed, built three
//      times in a row, nothing resetting Seed in between): identical
//      effective seeds and identical digests every time -- the original
//      repeated-scenario contamination this whole chain of tasks started
//      from.
//   B  Explicit seed reconfiguration, A(500) -> B(900) -> A(500): each
//      call's effective seed exactly matches what was configured for IT,
//      not the previous call's; A's two digests match, B's differs.
//   C  Configuration-state preservation: DeviceParameterSet::Seed itself is
//      byte-for-byte unchanged by any construction in A or B, at every
//      checkpoint.
//   D  Multi-backend differentiation within ONE call is unaffected: two
//      JBOF backends built together still get distinct per-device seeds.
//   E  Changing backend count across separate calls (1 -> 2 -> 1, same
//      configured seed throughout) does not let an intervening,
//      differently-shaped construction contaminate a later one.
//   F  A genuinely different configuration (flash geometry) still digests
//      differently -- the correction does not flatten real sensitivity.
#include <iostream>
#include <string>
#include <vector>

#include "DPUDevice.h"
#include "DPUParameterSet.h"
#include "DeviceParameterSet.h"
#include "Engine.h"
#include "FTL.h"
#include "GCAndWLUnitPageLevel.h"
#include "PhysicalConfigDigest.h"
#include "SSDDevice.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER StorageSubsystemBuilder::BuildStorageSubsystem "
	"configured_seed_is_isolated_from_construction_state";

const int kSeed = 500;
const int kOtherSeed = 900;

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
{
	std::cout << (condition ? "  PASS  " : "  FAIL  ") << what << std::endl;
	if (!condition) { if (!detail.empty()) { std::cout << "          " << detail << std::endl; } ++failures; }
	return condition;
}

void configureMinimalDevice(int seed)
{
	DeviceParameterSet::Seed = seed;
	DeviceParameterSet::Dynamic_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Threshold = 100;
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

std::string digestNow()
{
	StorageSubsystemParameterSet physical_parameters;
	return Utils::ConfigFingerprint(Utils::CanonicalPhysicalConfig(physical_parameters));
}

int ftlSeedOf(SSDDevice* device)
{
	SSD_Components::FTL* ftl = dynamic_cast<SSD_Components::FTL*>(device->GetFirmware());
	return ftl->preconditioning_seed;
}
int gcwlSeedOf(SSDDevice* device)
{
	SSD_Components::FTL* ftl = dynamic_cast<SSD_Components::FTL*>(device->GetFirmware());
	return ftl->GC_and_WL_Unit->random_generator.seed;
}

SSDDevice* buildSingleSSD(int configured_seed, StorageSubsystemParameterSet& params)
{
	configureMinimalDevice(configured_seed);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();
	return dynamic_cast<SSDDevice*>(StorageSubsystemBuilder::BuildStorageSubsystem(&params, oneStream()));
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	// A: repeated identical construction. Three SingleSSD builds, same
	// configured seed, nothing resetting DeviceParameterSet::Seed between
	// calls (the exact shape main()'s own per-scenario loop produces, and
	// the original repeated-scenario contamination this chain of tasks
	// started from).
	configureMinimalDevice(kSeed);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;

	Simulator->Reset();
	StorageSubsystemParameterSet params_a1;
	SSDDevice* device_a1 = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_a1, oneStream()));
	const std::string digest_a1 = digestNow();
	const int ftl_seed_a1 = device_a1 ? ftlSeedOf(device_a1) : -1;

	Simulator->Reset(); // no configureMinimalDevice() here: nothing should need it now
	StorageSubsystemParameterSet params_a2;
	SSDDevice* device_a2 = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_a2, oneStream()));
	const std::string digest_a2 = digestNow();
	const int ftl_seed_a2 = device_a2 ? ftlSeedOf(device_a2) : -1;

	Simulator->Reset();
	StorageSubsystemParameterSet params_a3;
	SSDDevice* device_a3 = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_a3, oneStream()));
	const std::string digest_a3 = digestNow();
	const int ftl_seed_a3 = device_a3 ? ftlSeedOf(device_a3) : -1;

	check(device_a1 && device_a2 && device_a3, "A: all three repeated-scenario builds produced a device");
	check(ftl_seed_a1 == kSeed, "A: the first call's effective FTL seed is exactly the configured value",
		"ftl_seed_a1=" + std::to_string(ftl_seed_a1));
	check(ftl_seed_a1 == ftl_seed_a2 && ftl_seed_a2 == ftl_seed_a3,
		"A: all three repeats consume the identical effective FTL seed",
		"ftl_seed_a1=" + std::to_string(ftl_seed_a1) + " ftl_seed_a2=" + std::to_string(ftl_seed_a2)
		+ " ftl_seed_a3=" + std::to_string(ftl_seed_a3));
	check(digest_a1 == digest_a2 && digest_a2 == digest_a3,
		"A: all three repeats digest identically",
		"digest_a1=" + digest_a1 + " digest_a2=" + digest_a2 + " digest_a3=" + digest_a3);

	// B: explicit seed reconfiguration. A(500) -> B(900) -> A(500). Each
	// call's effective seed must match what was configured FOR IT, not
	// the previous call's -- this is the exact case the first fix attempt
	// got wrong.
	StorageSubsystemParameterSet params_b1;
	SSDDevice* device_b1 = buildSingleSSD(kSeed, params_b1);
	const std::string digest_b1 = digestNow();
	const int ftl_seed_b1 = device_b1 ? ftlSeedOf(device_b1) : -1;
	const int configured_after_b1 = DeviceParameterSet::Seed;

	StorageSubsystemParameterSet params_b2;
	SSDDevice* device_b2 = buildSingleSSD(kOtherSeed, params_b2);
	const std::string digest_b2 = digestNow();
	const int ftl_seed_b2 = device_b2 ? ftlSeedOf(device_b2) : -1;
	const int configured_after_b2 = DeviceParameterSet::Seed;

	StorageSubsystemParameterSet params_b3;
	SSDDevice* device_b3 = buildSingleSSD(kSeed, params_b3);
	const std::string digest_b3 = digestNow();
	const int ftl_seed_b3 = device_b3 ? ftlSeedOf(device_b3) : -1;

	check(ftl_seed_b1 == kSeed, "B: call 1's effective seed is its own configured value (500)",
		"ftl_seed_b1=" + std::to_string(ftl_seed_b1));
	check(ftl_seed_b2 == kOtherSeed,
		"B: call 2's DIFFERENT configured seed (900) is respected, not overridden by call 1's",
		"ftl_seed_b2=" + std::to_string(ftl_seed_b2) + " (the first fix attempt's own defect: this used to be 500)");
	check(ftl_seed_b3 == kSeed,
		"B: call 3's effective seed returns to its own configured value (500), unaffected by call 2",
		"ftl_seed_b3=" + std::to_string(ftl_seed_b3));
	check(digest_b1 == digest_b3, "B: calls 1 and 3 (same configured seed) digest identically",
		"digest_b1=" + digest_b1 + " digest_b3=" + digest_b3);
	check(digest_b2 != digest_b1, "B: call 2's genuinely different seed digests differently",
		"digest_b1=" + digest_b1 + " digest_b2=" + digest_b2);

	// C: configuration-state preservation. DeviceParameterSet::Seed itself
	// -- the CONFIGURED value -- must be byte-for-byte unchanged by any
	// construction, at every checkpoint in A and B above.
	check(configured_after_b1 == kSeed,
		"C: DeviceParameterSet::Seed is unchanged by call 1's construction",
		"configured_after_b1=" + std::to_string(configured_after_b1));
	check(configured_after_b2 == kOtherSeed,
		"C: DeviceParameterSet::Seed is unchanged by call 2's construction",
		"configured_after_b2=" + std::to_string(configured_after_b2));

	// D: multi-device differentiation within ONE call is unaffected -- two
	// JBOF backends built together still get distinct per-device seeds
	// (reusing test_builder_gcwl_binding.cpp's own established check).
	configureMinimalDevice(kSeed);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::JBOF;
	StorageSubsystemParameterSet::SSD_Device_Count = 2;
	Simulator->Reset();
	StorageSubsystemParameterSet params_d;
	SplitFTLComponents::DPUDevice* dpu_d = dynamic_cast<SplitFTLComponents::DPUDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_d, oneStream()));
	if (dpu_d == nullptr || dpu_d->backend_ssds_ == nullptr) {
		check(false, "D: the multi-device path produced backend devices");
	} else {
		const int gcwl_seed_0 = gcwlSeedOf(dpu_d->backend_ssds_[0]);
		const int gcwl_seed_1 = gcwlSeedOf(dpu_d->backend_ssds_[1]);
		check(gcwl_seed_0 != gcwl_seed_1,
			"D: the two backends built in ONE call still get distinct GC/WL seeds",
			"gcwl_seed_0=" + std::to_string(gcwl_seed_0) + " gcwl_seed_1=" + std::to_string(gcwl_seed_1));
		check(ftlSeedOf(dpu_d->backend_ssds_[0]) == kSeed,
			"D: the first backend's FTL seed is exactly the configured value");
	}

	// E: changing backend count across separate calls (1 -> 2 -> 1, same
	// configured seed throughout) must not let an intervening, differently-
	// shaped construction contaminate a later one. Deliberately run AFTER
	// D (JBOF/SplitFTL's own backend build intentionally overwrites the
	// separate, unrelated static DeviceParameterSet::IO_Queue_Depth with
	// the resolved Backend_Queue_Depth -- a legitimate, out-of-scope
	// default resolution, not a seed issue of the kind this file pins; both E calls below
	// are JBOF too, so that resolution is identical and harmless here).
	configureMinimalDevice(kSeed);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::JBOF;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();
	StorageSubsystemParameterSet params_e1;
	SplitFTLComponents::DPUDevice* dpu_e1 = dynamic_cast<SplitFTLComponents::DPUDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_e1, oneStream()));
	const std::string digest_e1 = digestNow();
	const int ftl_seed_e1 = (dpu_e1 && dpu_e1->backend_ssds_) ? ftlSeedOf(dpu_e1->backend_ssds_[0]) : -1;

	configureMinimalDevice(kSeed);
	StorageSubsystemParameterSet::SSD_Device_Count = 2;
	Simulator->Reset();
	StorageSubsystemParameterSet params_e2;
	StorageSubsystemBuilder::BuildStorageSubsystem(&params_e2, oneStream());

	configureMinimalDevice(kSeed);
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();
	StorageSubsystemParameterSet params_e3;
	SplitFTLComponents::DPUDevice* dpu_e3 = dynamic_cast<SplitFTLComponents::DPUDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_e3, oneStream()));
	const std::string digest_e3 = digestNow();
	const int ftl_seed_e3 = (dpu_e3 && dpu_e3->backend_ssds_) ? ftlSeedOf(dpu_e3->backend_ssds_[0]) : -1;

	check(ftl_seed_e1 == kSeed, "E: the first 1-backend build's effective seed is the configured value");
	check(ftl_seed_e3 == ftl_seed_e1,
		"E: the repeated 1-backend build's effective seed is unaffected by the intervening 2-backend build",
		"ftl_seed_e1=" + std::to_string(ftl_seed_e1) + " ftl_seed_e3=" + std::to_string(ftl_seed_e3));
	check(digest_e3 == digest_e1,
		"E: the repeated 1-backend build's digest matches the original, unaffected by the 2-backend build",
		"digest_e1=" + digest_e1 + " digest_e3=" + digest_e3);

	// F: a genuinely different configuration (flash geometry) must still
	// digest differently -- the correction does not flatten real
	// sensitivity, only the spurious seed-overwrite/drift it replaces.
	configureMinimalDevice(kSeed);
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = 128; // different from 64 used elsewhere
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();
	StorageSubsystemParameterSet params_f;
	SSDDevice* device_f = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params_f, oneStream()));
	const std::string digest_f = digestNow();
	check(device_f != nullptr, "F: the differently-configured build produced a device");
	check(digest_f != digest_a1,
		"F: a genuinely different Block_No_Per_Plane still changes the digest",
		"digest_a1=" + digest_a1 + " digest_f=" + digest_f);

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
