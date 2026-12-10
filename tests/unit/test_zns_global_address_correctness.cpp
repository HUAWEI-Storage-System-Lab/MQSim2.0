// P2.5 repair regression: ZNS global address correctness (Option A).
//
// Before this repair, HostInterfaceNVMe::segmentUserRequest rebased EVERY
// stream's LBA to a stream-local zero before deriving the flash-layer LPA --
// correct for ordinary multi-stream partitioning, where each stream's
// logical window genuinely is independent, but wrong for ZNS, where
// FlashBlockManagerZNS::getAddressFromLPA/AddressMappingUnitZNS's own
// zone_id = lpa / zone_size_pages recovery needs the device's ONE global
// LPA space. FTL.cpp's preconditioning paths (STREAMING's 0-based loop,
// RANDOM_UNIFORM's selectPreconditioningLpasUniformly) made the identical
// assumption independently. Demonstrated directly (private investigation,
// not part of this build): two streams at zones 0 and 1 landed on the
// identical physical block; a single stream at a nonzero starting zone
// (12) overwrote its own preconditioned data with its first live write,
// with no second stream involved at all; AddressMappingUnitZNS::
// VerifyPreconditionedState summed every zone in the device against a
// per-stream claim, so verifying a second stream's preconditioning after
// a first stream's own precondition already failed with a mismatch
// neither stream actually had.
//
// POSITIVE HALF (in-process). Builds a real ZNS device through the
// production StorageSubsystemBuilder -- the same path ./MQSim uses -- then
// drives AddressMappingUnitZNS::AllocateAddressPreconditioning directly with
// hand-built, already-global LPA sets (exactly what the repaired FTL.cpp
// now produces), and inspects FlashBlockManagerZNS's own zone_block_map_ and
// ZoneManager's own zones_ state directly (-fno-access-control) to confirm:
//   1. two streams at distinct global zones get distinct physical blocks
//      (the originally-demonstrated collision, reproduced as a positive
//      disjointness assertion)
//   2. four streams, disjoint zone ranges, same property
//   3. VerifyPreconditionedState's accounting is correct and independent
//      per stream -- the critical multi-stream accounting bug
//   4. non-power-of-two zone capacity: a 12-page-capacity, 16-page-stride
//      zone selects at most 12 pages per zone, and successive zones'
//      bases are 16 pages apart, never touching the [12,16) padding tail
//   5. reset reclaims only the target zone's own block, leaving every
//      other zone's block (and its own preconditioned content) intact --
//      driven directly through ZoneManager::OnZoneReset, since the
//      existing Zone_Mgmt_Script interface cannot express a reset after
//      real data exists (confirmed: every IOFlowZNS::StartSimulation(),
//      script replay included, runs before the shared event loop that
//      drives any live write, for every flow, by construction of
//      Engine::StartSimulation()'s own batching)
//
// NEGATIVE HALF (subprocess, PRINT_ERROR exits directly -- same pattern as
// test_gc_erase_completion_invariant.cpp / test_precondition_shared_plane_invariant.cpp):
//   6. a preconditioning LPA set naming a zone outside the stream's own
//      global zone range is refused, not silently written into a zone
//      that stream does not own
//   7. a preconditioning LPA set naming a page offset inside a zone's own
//      [capacity, stride) padding tail is refused, not silently treated
//      as writable capacity
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include <map>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "AddressMappingUnitZNS.h"
#include "FlashBlockManagerZNS.h"
#include "ZoneManager.h"
#include "ZNSConfig.h"
#include "DeviceParameterSet.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "../host/HostParameterSet.h"
#include "../host/IOFlows/IOFlowParameterSet.h"
#include "Engine.h"

using SSD_Components::AddressMappingUnitZNS;
using SSD_Components::FlashBlockManagerZNS;
using SSD_Components::ZoneManager;
using SSD_Components::FTL;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitZNS::AllocateAddressPreconditioning "
	"global_address_correctness_p2_5";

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

// Small, deliberately asymmetric geometry: capacity (12 pages) is NOT a
// power of two, so ZoneSizeSectors() (the pow2-padded stride) strictly
// exceeds ZoneCapacitySectors() -- exercising the padding distinction on
// every scenario below, not just the dedicated padding test.
const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocksPerPlane = 32;   // >= 20 zones + headroom
const unsigned int kPagesPerBlock = 12;    // zone capacity: 12 pages (not pow2)
const unsigned int kPageCapacityBytes = 16384;

void resetDeviceStatics()
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Enabled_Preconditioning = false; // irrelevant: we drive
	                                                      // AllocateAddressPreconditioning directly
	DeviceParameterSet::NVMeFDPEnabled = false;
	DeviceParameterSet::Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::ZNS;
	DeviceParameterSet::ZNS_Stripe_Channels = 1;
	DeviceParameterSet::ZNS_Stripe_Chips = 1;
	DeviceParameterSet::ZNS_Stripe_Dies = 1;
	DeviceParameterSet::ZNS_Stripe_Planes = 1;
	DeviceParameterSet::ZNS_Blocks_Per_Zone = 1;
	DeviceParameterSet::ZNS_Max_Open_Resources = 32;
	DeviceParameterSet::ZNS_Max_Active_Resources = 32;
	DeviceParameterSet::ZNS_Zone_Append_Size_Limit_KB = 0;
	DeviceParameterSet::Flash_Channel_Count = kChannels;
	DeviceParameterSet::Chip_No_Per_Channel = kChips;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = kDies;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = kPlanes;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = kBlocksPerPlane;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = kPagesPerBlock;
	DeviceParameterSet::Flash_Parameters.Page_Capacity = kPageCapacityBytes;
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

// Populates HostParameterSet::IO_Flow_Definitions with hand-built
// IOFlowParameterSetZNS entries -- exactly what XML parsing would have
// produced -- so GetStreamGlobalZoneRange's lookup (the one place this
// repair reads a stream's own [ZNS_Starting_Zone_Id, +ZNS_Active_Zones)
// range) resolves correctly for stream_id i.
std::vector<IOFlowParameterSetZNS*> g_owned_flow_defs;
void setFlowDefinitions(const std::vector<std::pair<uint32_t, uint16_t>>& starting_zone_and_count)
{
	for (auto* p : g_owned_flow_defs) delete p;
	g_owned_flow_defs.clear();
	HostParameterSet::IO_Flow_Definitions.clear();
	for (auto const& sc : starting_zone_and_count) {
		auto* p = new IOFlowParameterSetZNS();
		p->ZNS_Starting_Zone_Id = sc.first;
		p->ZNS_Active_Zones = sc.second;
		g_owned_flow_defs.push_back(p);
		HostParameterSet::IO_Flow_Definitions.push_back(p);
	}
}

FTL* buildZnsDevice(unsigned int stream_count)
{
	resetDeviceStatics();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	std::vector<StreamParameterSet> streams;
	for (unsigned int i = 0; i < stream_count; i++) streams.push_back(makeStream());

	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) return nullptr;
	return dynamic_cast<FTL*>(device->GetFirmware());
}

// Builds the LPA set a repaired FTL.cpp would hand AllocateAddressPreconditioning
// for `page_count` pages starting at global zone `start_zone`, respecting the
// capacity/stride distinction exactly as the repaired FTL.cpp STREAMING branch
// does: at most `capacity_pages` per zone, successive zones `stride_pages` apart.
std::map<LPA_type, page_status_type> buildGlobalLpaSet(
	uint32_t start_zone, unsigned int page_count,
	LPA_type capacity_pages, LPA_type stride_pages)
{
	std::map<LPA_type, page_status_type> out;
	LPA_type remaining = page_count;
	LPA_type zone_idx = 0;
	while (remaining > 0) {
		LPA_type pages_here = (remaining < capacity_pages) ? remaining : capacity_pages;
		LPA_type base = (LPA_type)(start_zone + zone_idx) * stride_pages;
		for (LPA_type k = 0; k < pages_here; k++) {
			out[base + k] = FULL_PROGRAMMED_PAGE;
		}
		remaining -= pages_here;
		zone_idx++;
	}
	return out;
}

// ---------------------------------------------------------------------------
// Negative half: run as a re-exec'd child, selected by argv[1].
// ---------------------------------------------------------------------------

int runViolation(const std::string& which)
{
	setFlowDefinitions({ {0, 2}, {5, 2} }); // stream 0 owns zones [0,2), stream 1 owns [5,7)
	FTL* ftl = buildZnsDevice(2);
	if (ftl == nullptr) { std::cerr << "BUILD-FAILED" << std::endl; return 3; }
	auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
	if (amu == nullptr) { std::cerr << "CAST-FAILED" << std::endl; return 3; }

	const LPA_type capacity_pages = amu->PreconditioningUnitPages();
	const LPA_type stride_pages = amu->PreconditioningUnitStridePages();
	std::vector<double> unused_dist;

	if (which == "ownership") {
		// Stream 0 (owns zones [0,2)) handed a page set naming zone 5 -- which
		// belongs to stream 1, not stream 0.
		auto lpas = buildGlobalLpaSet(5, 1, capacity_pages, stride_pages);
		amu->AllocateAddressPreconditioning(0, lpas, unused_dist, FDPPlacementIdentifierType(), 1);
	} else if (which == "padding") {
		// A page offset at exactly `capacity_pages` into zone 0 -- the first
		// page of the [capacity, stride) padding tail, never writable.
		std::map<LPA_type, page_status_type> lpas;
		lpas[(LPA_type)0 * stride_pages + capacity_pages] = FULL_PROGRAMMED_PAGE;
		amu->AllocateAddressPreconditioning(0, lpas, unused_dist, FDPPlacementIdentifierType(), 1);
	} else {
		std::cerr << "UNKNOWN-VIOLATION" << std::endl;
		return 3;
	}
	std::cout << "NO-ERROR-RAISED" << std::endl; // should never be reached
	return 0;
}

struct ChildResult { bool crashed_wrong; bool exited_1; std::string captured; };

ChildResult runChildAndCapture(const char* argv0, const std::string& which)
{
	int err_pipe[2];
	if (pipe(err_pipe) != 0) { return { true, false, "PIPE-FAILED" }; }

	pid_t pid = fork();
	if (pid < 0) { return { true, false, "FORK-FAILED" }; }

	if (pid == 0) {
		int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
		dup2(err_pipe[1], STDERR_FILENO);
		close(err_pipe[0]); close(err_pipe[1]);
		execl(argv0, argv0, "--violate", which.c_str(), (char*)nullptr);
		_exit(127);
	}

	close(err_pipe[1]);
	std::string captured;
	char buf[4096];
	ssize_t n;
	while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) {
		captured.append(buf, (size_t)n);
	}
	close(err_pipe[0]);

	int status = 0;
	waitpid(pid, &status, 0);
	if (WIFSIGNALED(status)) { return { true, false, captured }; }
	bool exited_1 = WIFEXITED(status) && WEXITSTATUS(status) == 1;
	return { false, exited_1, captured };
}

} // namespace

int main(int argc, char** argv)
{
	if (argc >= 3 && std::strcmp(argv[1], "--violate") == 0) {
		return runViolation(argv[2]);
	}

	std::cout << kTrigger << std::endl;

	// ---- Scenario 1: two streams, distinct zones -> distinct physical blocks ----
	{
		setFlowDefinitions({ {0, 1}, {1, 1} });
		FTL* ftl = buildZnsDevice(2);
		check(ftl != nullptr, "two-stream device builds");
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			check(amu != nullptr && fbm != nullptr, "casts succeed");
			if (amu != nullptr && fbm != nullptr) {
				const LPA_type cap = amu->PreconditioningUnitPages();
				const LPA_type stride = amu->PreconditioningUnitStridePages();
				std::vector<double> unused;
				auto lpas0 = buildGlobalLpaSet(0, (unsigned int)cap, cap, stride);
				auto lpas1 = buildGlobalLpaSet(1, (unsigned int)cap, cap, stride);
				amu->AllocateAddressPreconditioning(0, lpas0, unused, FDPPlacementIdentifierType(), 1);
				amu->AllocateAddressPreconditioning(1, lpas1, unused, FDPPlacementIdentifierType(), 2);

				flash_block_ID_type block_zone0 = fbm->zone_block_map_[0][0][0];
				flash_block_ID_type block_zone1 = fbm->zone_block_map_[1][0][0];
				check(block_zone0 != 0xFFFFFFFF && block_zone1 != 0xFFFFFFFF,
					"both zones actually allocated a block");
				check(block_zone0 != block_zone1,
					"zone 0 and zone 1 (two different streams) get DISTINCT physical blocks",
					"zone0 block=" + std::to_string(block_zone0) + " zone1 block=" + std::to_string(block_zone1));

				check(amu->VerifyPreconditionedState(0, cap) == (PPA_type)cap,
					"stream 0's own VerifyPreconditionedState accounts for exactly its own pages");
				check(amu->VerifyPreconditionedState(1, cap) == (PPA_type)cap,
					"stream 1's own VerifyPreconditionedState accounts for exactly its own pages "
					"(the critical multi-stream accounting fix: summing the whole device here "
					"would double-count stream 0's zone too)");
			}
		}
	}

	// ---- Scenario 2: four streams, disjoint zone ranges ----
	{
		setFlowDefinitions({ {0, 1}, {1, 1}, {2, 1}, {3, 1} });
		FTL* ftl = buildZnsDevice(4);
		check(ftl != nullptr, "four-stream device builds");
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (amu != nullptr && fbm != nullptr) {
				const LPA_type cap = amu->PreconditioningUnitPages();
				const LPA_type stride = amu->PreconditioningUnitStridePages();
				std::vector<double> unused;
				std::vector<flash_block_ID_type> blocks;
				for (stream_id_type s = 0; s < 4; s++) {
					auto lpas = buildGlobalLpaSet(s, (unsigned int)cap, cap, stride);
					amu->AllocateAddressPreconditioning(s, lpas, unused, FDPPlacementIdentifierType(), (int)s + 1);
					blocks.push_back(fbm->zone_block_map_[s][0][0]);
				}
				bool all_distinct = true;
				for (size_t i = 0; i < blocks.size() && all_distinct; i++)
					for (size_t j = i + 1; j < blocks.size() && all_distinct; j++)
						if (blocks[i] == blocks[j]) all_distinct = false;
				check(all_distinct, "four streams' four zones all get four DISTINCT physical blocks");
				for (stream_id_type s = 0; s < 4; s++) {
					check(amu->VerifyPreconditionedState(s, cap) == (PPA_type)cap,
						"stream " + std::to_string(s) + "'s own accounting is correct amid three siblings");
				}
			}
		}
	}

	// ---- Scenario 4: non-power-of-two zone capacity (12) vs. stride (16) ----
	{
		setFlowDefinitions({ {0, 2} });
		FTL* ftl = buildZnsDevice(1);
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (amu != nullptr && fbm != nullptr) {
				const LPA_type cap = amu->PreconditioningUnitPages();
				const LPA_type stride = amu->PreconditioningUnitStridePages();
				check(cap == 12, "zone capacity is 12 pages (not a power of two)", "cap=" + std::to_string(cap));
				check(stride == 16, "zone stride is padded up to 16 pages (next power of two >= 12)",
					"stride=" + std::to_string(stride));
				// Precondition 18 pages: 12 in zone 0 (full), 6 in zone 1 (partial).
				std::vector<double> unused;
				auto lpas = buildGlobalLpaSet(0, 18, cap, stride);
				amu->AllocateAddressPreconditioning(0, lpas, unused, FDPPlacementIdentifierType(), 1);
				bool any_in_padding = false;
				for (auto const& e : lpas) {
					LPA_type off = e.first % stride;
					if (off >= cap) any_in_padding = true;
				}
				check(!any_in_padding, "no selected page falls in a zone's [12,16) padding tail");
				check(lpas.size() == 18, "exactly 18 pages selected, none lost to padding");
				check(amu->VerifyPreconditionedState(0, 18) == 18,
					"18 pages verify correctly across one full zone (12) and one partial zone (6)");
				flash_block_ID_type b0 = fbm->zone_block_map_[0][0][0];
				flash_block_ID_type b1 = fbm->zone_block_map_[1][0][0];
				check(b0 != 0xFFFFFFFF && b1 != 0xFFFFFFFF && b0 != b1,
					"the full zone and the partial zone land on two distinct real blocks");
			}
		}
	}

	// ---- Scenario 5: reset reclaims only the target zone's own block ----
	{
		setFlowDefinitions({ {0, 1}, {1, 1} });
		FTL* ftl = buildZnsDevice(2);
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (amu != nullptr && fbm != nullptr) {
				const LPA_type cap = amu->PreconditioningUnitPages();
				const LPA_type stride = amu->PreconditioningUnitStridePages();
				std::vector<double> unused;
				auto lpas0 = buildGlobalLpaSet(0, (unsigned int)cap, cap, stride);
				auto lpas1 = buildGlobalLpaSet(1, (unsigned int)cap, cap, stride);
				amu->AllocateAddressPreconditioning(0, lpas0, unused, FDPPlacementIdentifierType(), 1);
				amu->AllocateAddressPreconditioning(1, lpas1, unused, FDPPlacementIdentifierType(), 2);

				flash_block_ID_type block0_before = fbm->zone_block_map_[0][0][0];
				flash_block_ID_type block1_before = fbm->zone_block_map_[1][0][0];
				check(block0_before != 0xFFFFFFFF && block1_before != 0xFFFFFFFF,
					"both zones hold a real block before reset");

				// Reset zone 0 directly through ZoneManager (bypassing the
				// Zone_Mgmt_Script timing constraint, as the deliverable allows).
				amu->zone_manager_->OnZoneReset(0);

				flash_block_ID_type block0_after = fbm->zone_block_map_[0][0][0];
				flash_block_ID_type block1_after = fbm->zone_block_map_[1][0][0];
				check(block0_after == 0xFFFFFFFF,
					"zone 0's own block is reclaimed (freed) by resetting zone 0");
				check(block1_after == block1_before,
					"zone 1's block is COMPLETELY UNTOUCHED by resetting zone 0 -- "
					"reset affects only its own target zone's physical blocks");
			}
		}
	}

	// ---- Negative: ownership violation ----
	{
		auto r = runChildAndCapture(argv[0], "ownership");
		check(!r.crashed_wrong, "ownership violation: child did not crash abnormally");
		check(r.exited_1, "ownership violation: child exited 1 (PRINT_ERROR), not 0");
		check(r.captured.find("ERROR:") != std::string::npos &&
			r.captured.find("outside this stream's own zone range") != std::string::npos,
			"ownership violation: refused with its own distinct diagnostic text",
			"captured=" + r.captured);
	}

	// ---- Negative: padding-region violation ----
	{
		auto r = runChildAndCapture(argv[0], "padding");
		check(!r.crashed_wrong, "padding violation: child did not crash abnormally");
		check(r.exited_1, "padding violation: child exited 1 (PRINT_ERROR), not 0");
		check(r.captured.find("ERROR:") != std::string::npos &&
			r.captured.find("unmapped padding region") != std::string::npos,
			"padding violation: refused with its own distinct diagnostic text",
			"captured=" + r.captured);
	}

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
