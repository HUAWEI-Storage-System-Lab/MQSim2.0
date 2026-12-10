// P2.2 repair regression: AddressMappingUnitPageLevel::VerifyPreconditionedState
// no longer compares a device-global PPA against a per-stream capacity count,
// and no longer sums a plane-wide valid-page counter across sibling streams.
//
// POSITIVE HALF (in-process). Builds real, fully-wired devices through the
// production StorageSubsystemBuilder -- the same path ./MQSim uses -- across
// the plane-sharing x occupancy matrix that previously failed:
//   1. single stream, zero and nonzero occupancy
//   2. two streams, disjoint planes, zero and nonzero occupancy
//   3. two streams, fully overlapping planes, zero and nonzero occupancy
//   4. partially overlapping plane assignments
//   5. asymmetric occupancy (0/30, 30/0, distinct nonzero percentages)
//   6. reversed stream initialization order
//   7. NVMeFDPEnabled true and false on the same shared-plane shape
// Every one of these previously reproduced "outside the stream's N physical
// pages" or "mapping table accounts for only ... " on this source tree
// (confirmed directly, see the P2.2 triage). Success here is simply that
// FTL::PerformPrecondition (invoked through the real public
// SSDDevice::PerformPreconditioning entry point, exactly as HostSystem calls
// it) returns without PRINT_ERROR firing.
//
// NEGATIVE HALF (subprocess). PRINT_ERROR calls exit(1) directly, so proving
// the repaired invariant still detects real corruption needs a child process
// per violation, following this repository's own established pattern (see
// test_gc_erase_completion_invariant.cpp). Each child preconditions a real,
// valid two-stream shared-plane device exactly as the positive half does,
// then corrupts ONE piece of state the old code never checked and the new
// code does, and calls VerifyPreconditionedState again directly:
//   8. an out-of-device-bound global PPA written into the mapping table
//   9. an in-bounds PPA that decodes to a plane outside the stream's own
//      permitted channel/chip/die/plane set
//  10. a block whose own Stream_id ownership tag does not match the stream
//      whose mapping table points at it (wrong ownership / inconsistent
//      reverse mapping)
// Each is asserted to fail with ITS OWN distinct diagnostic text, not merely
// a nonzero exit status -- so a test that happened to crash for an unrelated
// reason would not read as success.
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerBase.h"
#include "DeviceParameterSet.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "../utils/WorkloadStatistics.h"
#include "Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::FTL;
using SSD_Components::FlashBlockManagerBase;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::VerifyPreconditionedState "
	"shared_plane_accounting_p2_2";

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

// Small enough to precondition quickly, large enough that two streams sharing
// it at the occupancies below is a real, nontrivial configuration -- not the
// degenerate single-page case.
const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 4;
const unsigned int kBlocks = 128, kPages = 32;

void resetDeviceStatics()
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Enabled_Preconditioning = false;  // irrelevant here: we drive
	                                                       // PerformPrecondition directly
	DeviceParameterSet::NVMeFDPEnabled = false;
	DeviceParameterSet::Dynamic_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Threshold = 100;
	DeviceParameterSet::Address_Mapping = SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL;
	DeviceParameterSet::Ideal_Mapping_Table = true;
	DeviceParameterSet::CMT_Capacity = 1024 * 1024;
	DeviceParameterSet::Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
	DeviceParameterSet::Transaction_Scheduling_Policy = SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER;
	DeviceParameterSet::Overprovisioning_Ratio = 0.2;
	DeviceParameterSet::GC_Exec_Threshold = 0.05;
	DeviceParameterSet::Flash_Channel_Count = kChannels;
	DeviceParameterSet::Chip_No_Per_Channel = kChips;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = kDies;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = kPlanes;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = kBlocks;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = kPages;
}

// One flow occupying exactly the given plane IDs, at the given occupancy.
StreamParameterSet makeStream(const std::vector<flash_plane_ID_type>& plane_ids, unsigned int occupancy_pct)
{
	static std::vector<std::vector<flash_channel_ID_type>> channel_storage;
	static std::vector<std::vector<flash_chip_ID_type>> chip_storage;
	static std::vector<std::vector<flash_die_ID_type>> die_storage;
	static std::vector<std::vector<flash_plane_ID_type>> plane_storage;

	channel_storage.push_back({ 0 });
	chip_storage.push_back({ 0 });
	die_storage.push_back({ 0 });
	plane_storage.push_back(plane_ids);

	StreamParameterSet s;
	s.Initial_Occupancy_Percentage = occupancy_pct;
	s.Channel_IDs = channel_storage.back().data(); s.Channel_No = (int)channel_storage.back().size();
	s.Chip_IDs = chip_storage.back().data();       s.Chip_No = (int)chip_storage.back().size();
	s.Die_IDs = die_storage.back().data();         s.Die_No = (int)die_storage.back().size();
	s.Plane_IDs = plane_storage.back().data();     s.Plane_No = (int)plane_storage.back().size();
	return s;
}

// Builds a real device (through the production builder) with the given
// streams' plane assignments/occupancies, then preconditions it through the
// real, public SSDDevice entry point -- exactly as HostSystem does, just with
// hand-built WorkloadStatistics instead of ones derived from a workload XML.
// Returns the resulting FTL so callers can reach into it (positive callers
// just destroy it; the negative half additionally corrupts state through it).
FTL* buildAndPrecondition(const std::vector<StreamParameterSet>& streams,
                           const std::vector<double>& occupancy_ratios, bool fdp_enabled)
{
	resetDeviceStatics();
	DeviceParameterSet::NVMeFDPEnabled = fdp_enabled;
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) {
		return nullptr;
	}

	std::vector<Utils::WorkloadStatistics*> stats;
	for (std::size_t i = 0; i < streams.size(); i++) {
		auto* s = new Utils::WorkloadStatistics();
		s->Stream_id = (stream_id_type)i;
		s->Initial_occupancy_ratio = occupancy_ratios[i];
		s->Address_distribution_type = Utils::Address_Distribution_Type::RANDOM_UNIFORM;
		if (fdp_enabled) {
			s->Has_fdp_placement_identifier = true;
			s->Fdp_placement_identifier = FDPPlacementIdentifierType(0, 1);
		}
		stats.push_back(s);
	}
	device->PerformPreconditioning(stats);
	for (auto* s : stats) { delete s; }

	return dynamic_cast<FTL*>(device->GetFirmware());
}

std::vector<flash_plane_ID_type> planes(std::initializer_list<flash_plane_ID_type> ids)
{
	return std::vector<flash_plane_ID_type>(ids);
}

// ---------------------------------------------------------------------------
// Negative half: run as a re-exec'd child, selected by argv[1].
// ---------------------------------------------------------------------------

int runViolation(const std::string& which)
{
	std::vector<StreamParameterSet> streams{
		makeStream(planes({ 0, 1 }), 20),
		makeStream(planes({ 0, 1 }), 25),
	};
	FTL* ftl = buildAndPrecondition(streams, { 0.20, 0.25 }, /*fdp_enabled*/ false);
	if (ftl == nullptr) {
		std::cerr << "BUILD-FAILED" << std::endl;
		return 3;
	}
	auto* amu = dynamic_cast<AddressMappingUnitPageLevel*>(ftl->Address_Mapping_Unit);
	FlashBlockManagerBase* bm = dynamic_cast<FlashBlockManagerBase*>(ftl->BlockManager);
	if (amu == nullptr || bm == nullptr) {
		std::cerr << "CAST-FAILED" << std::endl;
		return 3;
	}

	// Reaching here means the real preconditioning + the repaired invariant
	// already accepted a genuinely valid state for both streams -- the
	// corruption below is deliberately introduced AFTER that, isolating the
	// violation from everything preconditioning itself does.
	SSD_Components::AddressMappingDomain* domain0 = amu->domains[0];

	// Find an LPA that stream 0 actually mapped, so the corruption replaces a
	// real entry rather than filling in previously-unmapped state.
	LPA_type victim_lpa = NO_LPA;
	for (LPA_type lpa = 0; lpa < domain0->availableLogicalPageNo; lpa++) {
		if (domain0->GlobalMappingTable[lpa].PPA != NO_PPA) { victim_lpa = lpa; break; }
	}
	if (victim_lpa == NO_LPA) {
		std::cerr << "NO-MAPPED-LPA-FOUND" << std::endl;
		return 3;
	}

	if (which == "invalid_ppa") {
		// (8) A PPA past the complete device's own physical page count.
		domain0->GlobalMappingTable[victim_lpa].PPA =
			(PPA_type)kChannels * kChips * kDies * kPlanes * kBlocks * kPages + 1;
	} else if (which == "wrong_plane") {
		// (9) An in-bounds PPA, but one this test's own geometry places on
		// plane 2 or 3 -- outside stream 0's permitted {0,1} plane set. The
		// device has only 1 channel/chip/die, so the PPA space is simply
		// plane-major: plane p's pages start at p * kBlocks * kPages.
		domain0->GlobalMappingTable[victim_lpa].PPA = (PPA_type)2 * kBlocks * kPages;
	} else if (which == "wrong_owner") {
		// (10) The mapping table is left alone; the BLOCK it points at is
		// re-tagged to a stream that never owned it.
		NVM::FlashMemory::PhysicalPageAddress addr;
		amu->ppaToAddress(domain0->GlobalMappingTable[victim_lpa].PPA, addr);
		SSD_Components::PlaneBookKeepingType* pbke = bm->GetPlaneBookkeepingEntry(addr);
		pbke->Blocks[addr.BlockID].Stream_id = 1;
	} else {
		std::cerr << "UNKNOWN-VIOLATION" << std::endl;
		return 3;
	}

	// Un-reached if the guard does not fire. A distinct exit code so the
	// parent can tell "guard missing" from "guard fired".
	amu->VerifyPreconditionedState(0, (LPA_type)(domain0->availableLogicalPageNo * 0.20 + 0.5));
	std::cerr << "GUARD-DID-NOT-FIRE" << std::endl;
	return 4;
}

// Forks, re-execs this binary with "--violate=<which>", and asserts the child
// failed through the repository's own error mechanism with the expected text.
void expectViolationCaught(const char* argv0, const std::string& which, const std::string& expected_text,
                            const std::string& label)
{
	int err_pipe[2];
	if (pipe(err_pipe) != 0) {
		check(false, label + ": could not create a pipe for the child's stderr");
		return;
	}
	const pid_t pid = fork();
	if (pid < 0) {
		check(false, label + ": could not fork the violation child");
		return;
	}
	if (pid == 0) {
		const int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) { dup2(devnull, STDIN_FILENO); }
		dup2(err_pipe[1], STDERR_FILENO);
		close(err_pipe[0]);
		close(err_pipe[1]);
		std::string arg = "--violate=" + which;
		execl(argv0, argv0, arg.c_str(), static_cast<char*>(nullptr));
		_exit(127);
	}
	close(err_pipe[1]);
	std::string captured;
	char buffer[4096];
	ssize_t n;
	while ((n = read(err_pipe[0], buffer, sizeof(buffer))) > 0) {
		captured.append(buffer, static_cast<std::size_t>(n));
	}
	close(err_pipe[0]);
	int status = 0;
	waitpid(pid, &status, 0);

	check(!WIFSIGNALED(status),
		label + ": the violation does NOT kill the process with a signal",
		WIFSIGNALED(status) ? ("killed by signal " + std::to_string(WTERMSIG(status))) : "");
	check(WIFEXITED(status) && WEXITSTATUS(status) != 127,
		label + ": the violation child actually ran (exec succeeded)");
	check(WIFEXITED(status) && WEXITSTATUS(status) != 3,
		label + ": the device built and preconditioned successfully before the violation",
		captured);
	check(WIFEXITED(status) && WEXITSTATUS(status) != 4,
		label + ": the repaired invariant fired -- it did not accept the corrupted state",
		captured.find("GUARD-DID-NOT-FIRE") != std::string::npos
			? "VerifyPreconditionedState returned normally instead of failing" : captured);
	check(WIFEXITED(status) && WEXITSTATUS(status) == 1,
		label + ": the child fails with the repository's error exit status 1",
		WIFEXITED(status) ? ("exit " + std::to_string(WEXITSTATUS(status))) : "");
	check(captured.find("ERROR:") != std::string::npos,
		label + ": the failure is reported through the repository's own error mechanism");
	check(captured.find(expected_text) != std::string::npos,
		label + ": the diagnostic names the specific invariant that was violated",
		captured.substr(0, 400));
}

}  // namespace

int main(int argc, char** argv)
{
	if (argc > 1 && std::strncmp(argv[1], "--violate=", 10) == 0) {
		return runViolation(std::string(argv[1] + 10));
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// ---- Positive matrix -----------------------------------------------
	struct Case {
		std::string label;
		std::vector<flash_plane_ID_type> p0, p1;
		double occ0, occ1;
		bool fdp;
	};
	const std::vector<Case> cases = {
		{ "1. single stream, zero occupancy",            {0,1,2,3}, {},        0.00, 0.00, false },
		{ "1. single stream, nonzero occupancy",         {0,1,2,3}, {},        0.20, 0.00, false },
		{ "2. disjoint planes, zero/zero",                {0,1},     {2,3},     0.00, 0.00, false },
		{ "2. disjoint planes, nonzero/nonzero",          {0,1},     {2,3},     0.20, 0.25, false },
		{ "3. fully overlapping planes, zero/zero",       {0,1,2,3}, {0,1,2,3}, 0.00, 0.00, false },
		{ "3. fully overlapping planes, nonzero/nonzero", {0,1,2,3}, {0,1,2,3}, 0.15, 0.10, false },
		{ "4. partially overlapping planes",              {0,1,2},   {1,2,3},   0.10, 0.10, false },
		{ "5. asymmetric occupancy 0/30",                 {0,1,2,3}, {0,1,2,3}, 0.00, 0.30, false },
		{ "5. asymmetric occupancy 30/0",                 {0,1,2,3}, {0,1,2,3}, 0.30, 0.00, false },
		{ "5. asymmetric occupancy distinct nonzero",     {0,1,2,3}, {0,1,2,3}, 0.12, 0.33, false },
		{ "7. FDP enabled, fully overlapping, nonzero",   {0,1,2,3}, {0,1,2,3}, 0.10, 0.10, true  },
		{ "7. FDP disabled, fully overlapping, nonzero",  {0,1,2,3}, {0,1,2,3}, 0.10, 0.10, false },
	};

	for (const auto& c : cases) {
		std::vector<StreamParameterSet> streams;
		std::vector<double> occ;
		streams.push_back(makeStream(c.p0, (unsigned int)(c.occ0 * 100 + 0.5)));
		occ.push_back(c.occ0);
		if (!c.p1.empty()) {
			streams.push_back(makeStream(c.p1, (unsigned int)(c.occ1 * 100 + 0.5)));
			occ.push_back(c.occ1);
		}
		FTL* ftl = buildAndPrecondition(streams, occ, c.fdp);
		check(ftl != nullptr, c.label + ": device built and preconditioned without PRINT_ERROR aborting the process");
	}

	// ---- 6. reversed stream initialization order -------------------------
	// Same fully-overlapping shape as case 3, but with stream 0 given the
	// SMALLER occupancy and stream 1 (processed second in FTL::PerformPrecondition's
	// own loop) the larger one, and run a second time with the roles swapped --
	// catches the specific ordering bug confirmed during the P2.2 triage, where
	// whichever stream is verified AFTER a sibling's own user-data precondition
	// has already run is the one exposed to sibling contamination.
	{
		std::vector<StreamParameterSet> fwd{ makeStream(planes({0,1,2,3}), 10), makeStream(planes({0,1,2,3}), 40) };
		FTL* f1 = buildAndPrecondition(fwd, {0.10, 0.40}, false);
		check(f1 != nullptr, "6. reversed order case A (small, then large occupancy)");

		std::vector<StreamParameterSet> rev{ makeStream(planes({0,1,2,3}), 40), makeStream(planes({0,1,2,3}), 10) };
		FTL* f2 = buildAndPrecondition(rev, {0.40, 0.10}, false);
		check(f2 != nullptr, "6. reversed order case B (large, then small occupancy)");
	}

	// ---- Negative half: 8, 9, 10 ------------------------------------------
	expectViolationCaught(argv[0], "invalid_ppa",
		"outside the device's", "8. invalid global PPA");
	expectViolationCaught(argv[0], "wrong_plane",
		"outside this stream's permitted channels/chips/dies/planes", "9. PPA outside stream's permitted resources");
	expectViolationCaught(argv[0], "wrong_owner",
		"that block's own bookkeeping records it as owned by stream", "10. incorrect block ownership");

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
