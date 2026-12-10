// P2-R3.4d.1: ZNS unwritten-read physical-allocation defect.
//
// Before this fix, FlashBlockManagerZNS::AllocateBlockPageForNonexistingUserRead
// called getAddressFromLPA with no read/write distinction. getAddressFromLPA's
// own "block_id == 0xFFFFFFFF" branch (needed so AllocateBlockPageUserWrite can
// allocate a zone's backing blocks lazily, on first touch) allocates a fresh
// physical block from the plane's free pool whenever it is reached -- including
// when the caller is a READ, which must never happen: a read has no data to
// place in a newly-allocated block, so the allocation is pure, silent capacity
// loss, confirmed directly by P2-R3.4d (a single unwritten read reduced a
// 32-block free pool to 31).
//
// This test drives FlashBlockManagerZNS directly (-fno-access-control), exactly
// as test_zns_stripe_group_mapping.cpp does, so it exercises the block manager's
// own contract independently of whichever upstream guards (AddressMappingUnitZNS's
// write-pointer check) happen to filter requests before they reach it -- the
// block manager itself must never allocate on a read, as a defense-in-depth
// invariant, not merely as a side effect of an upstream check always catching
// every unwritten-read case first.
//
// Before the fix: test1 fails (free pool shrinks from a read). After the fix
// (P2-R3.4d.4), an unwritten read is refused outright (PRINT_ERROR, this
// codebase's established convention -- see getAddressFromLPA's own
// allow_dynamic_allocation=false branch), so test1 and test4 now run their
// unwritten-read call in a forked child process and check that it exits
// nonzero with the expected refusal message, rather than returning normally
// into a pool-size comparison a terminated process could never reach.
// test2 confirms a write to the same lpa afterward still allocates normally
// (the fix does not disturb write allocation); test3 confirms a read of an
// already-written page still succeeds and resolves to the same address.
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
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
#include "NVMTransactionFlash.h"

using SSD_Components::FlashBlockManagerZNS;
using SSD_Components::FTL;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;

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

unsigned int zoneSizePages(const Geometry& g)
{
	return g.stripe_channels * g.stripe_chips * g.stripe_dies * g.stripe_planes
		* g.blocks_per_zone * g.page_no_per_block;
}

// Runs `action` in a forked child; the child's stdout/stderr (where
// PRINT_ERROR writes before calling exit(1)) is captured and returned
// alongside whether the child exited nonzero. The parent process (and its
// own FTL/device state) is completely unaffected -- fork() duplicates the
// address space, so the child's own allocation attempt and exit() never
// touch the parent's objects.
struct ChildResult {
	bool exited_nonzero;
	std::string output;
};

ChildResult runRefusedInChild(const std::function<void()>& action)
{
	int pipefd[2];
	if (pipe(pipefd) != 0) {
		return { false, "pipe() failed" };
	}
	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return { false, "fork() failed" };
	}
	if (pid == 0) {
		// Child: redirect both stdout and stderr to the pipe, run the
		// (expected-to-be-fatal) action, then exit 0 if it unexpectedly
		// returns -- the parent only cares whether the child's exit code
		// was nonzero, which it will not be if the refusal never fired.
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[1]);
		action();
		_exit(0);
	}
	// Parent
	close(pipefd[1]);
	std::string output;
	char buf[4096];
	ssize_t n;
	while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
		output.append(buf, (size_t)n);
	}
	close(pipefd[0]);
	int status = 0;
	waitpid(pid, &status, 0);
	bool exited_nonzero = WIFEXITED(status) && WEXITSTATUS(status) != 0;
	return { exited_nonzero, output };
}

} // namespace

int main()
{
	// ---- Test 1: a READ of an LPA that was never written must be refused
	// outright (PRINT_ERROR -> exit nonzero), never silently allocate a
	// physical block. Run in a forked child: a process that calls
	// PRINT_ERROR cannot return to compare pool sizes afterward, so the
	// child's own exit status and captured output ARE the assertion. ----
	{
		ChildResult r = runRefusedInChild([]() {
			Geometry g;
			g.channels = 1; g.block_no_per_plane = 32; g.blocks_per_zone = 1;
			FTL* ftl = buildZnsDevice(g);
			if (ftl == nullptr) return;
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm == nullptr) return;

			NVMTransactionFlashRD rd(Transaction_Source_Type::USERIO, 0,
				/*data_size_in_byte=*/16384, /*lpa=*/0, /*ppa=*/0,
				/*related_user_IO_request=*/nullptr, /*content=*/0,
				/*read_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull, /*data_timestamp=*/0);
			// lpa=0: zone 0, first page -- never written
			fbm->AllocateBlockPageForNonexistingUserRead(&rd);
		});
		check(r.exited_nonzero,
			"test1: an unwritten read is refused (process exits nonzero), not silently allocated",
			"child output: " + r.output);
		check(r.output.find("must never allocate") != std::string::npos,
			"test1: the refusal message names the actual reason (never-allocate-on-read)",
			"child output: " + r.output);
	}

	// ---- Test 2: a WRITE to the same LPA afterward still allocates
	// normally -- the fix must not disturb write allocation. ----
	{
		Geometry g;
		g.channels = 1; g.block_no_per_plane = 32; g.blocks_per_zone = 1;
		FTL* ftl = buildZnsDevice(g);
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				unsigned int free_before = (unsigned int)fbm->plane_manager[0][0][0][0].Free_block_pool.size();

				NVMTransactionFlashWR wr(Transaction_Source_Type::USERIO, 0,
					/*data_size_in_byte=*/16384, /*lpa=*/0, /*user_io_request=*/nullptr,
					/*content=*/0, /*write_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull,
					/*data_timestamp=*/0);
				fbm->AllocateBlockPageUserWrite(&wr);

				unsigned int free_after = (unsigned int)fbm->plane_manager[0][0][0][0].Free_block_pool.size();
				check(free_after + 1 == free_before,
					"test2: a write still allocates exactly one physical block, unchanged by the read fix",
					"free_before=" + std::to_string(free_before) + " free_after=" + std::to_string(free_after));

				bool now_allocated = fbm->zone_block_map_[0][0][0] != 0xFFFFFFFF;
				check(now_allocated, "test2: the zone's block-map entry is now allocated by the write");
			}
		}
	}

	// ---- Test 3: once a page HAS been written, reading it must resolve to
	// the exact same physical address the write used, and must not allocate
	// a second block (the resident mapping is reused, not re-allocated). ----
	{
		Geometry g;
		g.channels = 1; g.block_no_per_plane = 32; g.blocks_per_zone = 1;
		FTL* ftl = buildZnsDevice(g);
		if (ftl != nullptr) {
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm != nullptr) {
				NVMTransactionFlashWR wr(Transaction_Source_Type::USERIO, 0,
					/*data_size_in_byte=*/16384, /*lpa=*/0, /*user_io_request=*/nullptr,
					/*content=*/0, /*write_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull,
					/*data_timestamp=*/0);
				fbm->AllocateBlockPageUserWrite(&wr);

				unsigned int free_after_write = (unsigned int)fbm->plane_manager[0][0][0][0].Free_block_pool.size();

				NVMTransactionFlashRD rd(Transaction_Source_Type::USERIO, 0,
					/*data_size_in_byte=*/16384, /*lpa=*/0, /*ppa=*/0,
					/*related_user_IO_request=*/nullptr, /*content=*/0,
					/*read_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull, /*data_timestamp=*/0);
				fbm->AllocateBlockPageForNonexistingUserRead(&rd);

				unsigned int free_after_read = (unsigned int)fbm->plane_manager[0][0][0][0].Free_block_pool.size();

				check(free_after_read == free_after_write,
					"test3: reading an already-written page allocates nothing further",
					"free_after_write=" + std::to_string(free_after_write) + " free_after_read=" + std::to_string(free_after_read));
				check(rd.address.BlockID == wr.address.BlockID
					&& rd.address.ChannelID == wr.address.ChannelID
					&& rd.address.ChipID == wr.address.ChipID
					&& rd.address.DieID == wr.address.DieID
					&& rd.address.PlaneID == wr.address.PlaneID,
					"test3: the read resolves to the exact same physical address the write used");
			}
		}
	}

	// ---- Test 4: an unwritten read in a zone assigned to a non-default
	// physical stripe group (P2-R3.4c) must ALSO be refused, not merely the
	// group-0 case test1 already covers -- the nonallocating check runs
	// before the group-aware address decode would matter, but confirm this
	// directly rather than assuming it generalizes across groups. ----
	{
		ChildResult r = runRefusedInChild([]() {
			Geometry g;
			g.channels = 4; g.stripe_channels = 1;
			g.block_no_per_plane = 8; g.blocks_per_zone = 2; // zones_per_group = 4
			FTL* ftl = buildZnsDevice(g);
			if (ftl == nullptr) return;
			auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
			if (fbm == nullptr) return;

			unsigned int zone_size = zoneSizePages(g);
			NVMTransactionFlashRD rd1(Transaction_Source_Type::USERIO, 0,
				/*data_size_in_byte=*/16384, /*lpa=*/(LPA_type)1 * zone_size, /*ppa=*/0,
				/*related_user_IO_request=*/nullptr, /*content=*/0,
				/*read_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull, /*data_timestamp=*/0);
			// lpa = zone 1's first page -> channel 1 (a non-default group), never written
			fbm->AllocateBlockPageForNonexistingUserRead(&rd1);
		});
		check(r.exited_nonzero,
			"test4: an unwritten read in a non-default stripe group is also refused",
			"child output: " + r.output);
	}

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
	} else {
		std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	}
	return failures == 0 ? 0 : 1;
}
