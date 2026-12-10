// The translation directory must never be indexed with an out-of-range MVPN.
//
// N-51, defence in depth.  `GlobalTranslationDirectory` is a plain array of
// `Total_translation_pages_no + 1` entries.  In the `Holds_mapping_data` branch
// of `SetBarrierForAccessingPhysicalBlock` the index comes from a flash page's
// metadata, which is only an MVPN if the block really is a translation block.
// When a data block was mislabelled -- which is what N-51's primary fix stops --
// the metadata was a data LPA, up to `availableLogicalPageNo`, hundreds of times
// the directory's length.  Indexing with it was undefined behaviour reached
// BEFORE the diagnostic that reported the mismatch, and had that diagnostic been
// absent the relocation would have gone on to WRITE the same out-of-bounds entry.
//
// WHAT THIS PINS.  Two things, on either side of the boundary:
//
//   * an out-of-range MVPN is refused with a controlled diagnostic, without
//     dereferencing the directory -- the process must not be killed by a signal,
//     and the mismatch diagnostic must NOT appear, because failing on the range
//     means the comparison was never reached;
//   * `Total_translation_pages_no` itself is NOT refused.  That index is
//     reachable in ordinary operation: an MVPN is `lpa / entries_per_page` and
//     the highest valid LPA is `availableLogicalPageNo - 1`, which lands on
//     `Total_translation_pages_no` whenever the capacity is not an exact
//     multiple of the entries per page.  It is also the last entry the
//     constructor allocates and initialises.  A guard that rejected it would
//     turn a legal state into an abort.
//
// The guard is defence in depth: with the block type corrected it cannot fire in
// a valid run, so nothing else in the suite depends on triggering it.
//
// PRINT_ERROR ends the process by design, so each case runs in a forked child
// and the parent inspects the exit status and stderr -- the same arrangement
// test_gc_erase_completion_invariant uses.
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "NVMPHYONFI.h"
#include "Stats.h"
#include "../utils/LogicalAddressPartitioningUnit.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::MVPN_type;
using Utils::LogicalAddressPartition;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::SetBarrierForAccessingPhysicalBlock "
	"translation_directory_index_is_range_checked";

int failures = 0;

bool check(bool condition, const std::string& what, const std::string& detail = "")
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
	return condition;
}

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocks = 64, kPages = 64, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;

std::vector<std::unique_ptr<DeviceStats>> stats_pool;

DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) {
		one.push_back((flash_channel_ID_type)i);
	}
	out.push_back(one);
	return out;
}

LogicalAddressPartition partitionForDevice()
{
	return LogicalAddressPartition(HostInterface_Types::NVME, kStreams,
		kChannels, kChips, kDies, kPlanes,
		assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
		kBlocks, kPages, kSectorsPerPage, kOverprovisioning);
}

// Returns whatever metadata the case under test needs the page to carry.
LPA_type g_metadata = 0;

class StubPhy : public SSD_Components::NVMPHYONFI
{
public:
	StubPhy() : NVMPHYONFI("n51.phy", kChannels, kChips, kDies, kPlanes) {}
	LPA_type GetMetadata(flash_channel_ID_type, flash_chip_ID_type, flash_die_ID_type,
		flash_plane_ID_type, flash_block_ID_type, flash_page_ID_type) override
	{ return g_metadata; }
	SSD_Components::BusChannelStatus GetChannelStatus(flash_channel_ID_type) override
	{ return SSD_Components::BusChannelStatus::IDLE; }
	NVM::FlashMemory::FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override
	{ return nullptr; }
	bool HasSuspendedCommand(NVM::FlashMemory::FlashChip*) override { return false; }
	SSD_Components::ChipStatus GetChipStatus(NVM::FlashMemory::FlashChip*) override
	{ return SSD_Components::ChipStatus::IDLE; }
	bool IsDieAvailable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return true; }
	bool IsDieSuspendable(NVM::FlashMemory::FlashChip*, flash_die_ID_type) override { return false; }
	sim_time_type ExpectedFinishTime(NVM::FlashMemory::FlashChip*) override { return 0; }
	void SendCommandToChip(std::list<SSD_Components::NVMTransactionFlash*>&) override {}
	void ChangeFlashPageStatusForPreconditioning(const PhysicalPageAddress&, const LPA_type) override {}
	void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, const void*) override {}
	void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, void*) override {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(SSD_Components::NVMPHYONFI* phy, SSD_Components::FlashBlockManagerBase* bm)
		: AddressMappingUnitPageLevel("n51.amu", /*ftl*/ nullptr, phy, bm,
			/*ideal_mapping_table*/ false, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice()) {}
	using AddressMappingUnitPageLevel::domains;
	MVPN_type highestValidMvpn() { return domains[0]->Total_translation_pages_no; }
};

// Present one valid page of a block that claims to hold mapping data, whose
// metadata is the value under test, and ask for the GC barrier.
int runViolation(bool out_of_range)
{
	StubPhy phy;
	FlashBlockManagerMultiStream bm(nullptr, /*max_erase*/ 1000, kStreams,
		kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
	AmuProbe amu(&phy, &bm);

	PhysicalPageAddress block_address(0, 0, 0, 0, /*block*/ 5, 0);
	SSD_Components::PlaneBookKeepingType* pbk = bm.GetPlaneBookkeepingEntry(block_address);
	SSD_Components::BlockPoolSlotType* block = &pbk->Blocks[5];
	block->Holds_mapping_data = true;
	block->Stream_id = 0;
	block->Current_page_write_index = 1;   // page 0 is valid by default

	g_metadata = out_of_range ? (LPA_type)(amu.highestValidMvpn() + 1000)
	                          : (LPA_type)amu.highestValidMvpn();

	amu.SetBarrierForAccessingPhysicalBlock(block_address);

	// Only reachable if neither check fired.
	std::cerr << "GUARD-DID-NOT-FIRE" << std::endl;
	return 3;
}

struct ChildResult { int status; std::string err; };

ChildResult runChild(char** argv, const char* flag)
{
	int err_pipe[2];
	ChildResult r{-1, ""};
	if (pipe(err_pipe) != 0) { return r; }
	const pid_t pid = fork();
	if (pid < 0) { return r; }
	if (pid == 0) {
		// PRINT_ERROR performs a std::cin.get() before exiting, so the child must
		// see EOF on stdin or it would block forever.
		const int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0) { dup2(devnull, STDIN_FILENO); }
		dup2(err_pipe[1], STDERR_FILENO);
		close(err_pipe[0]);
		close(err_pipe[1]);
		execl(argv[0], argv[0], flag, static_cast<char*>(nullptr));
		_exit(127);
	}
	close(err_pipe[1]);
	char buffer[4096];
	ssize_t n;
	while ((n = read(err_pipe[0], buffer, sizeof(buffer))) > 0) {
		r.err.append(buffer, static_cast<std::size_t>(n));
	}
	close(err_pipe[0]);
	waitpid(pid, &r.status, 0);
	return r;
}

}  // namespace

int main(int argc, char** argv)
{
	if (argc > 1 && std::strcmp(argv[1], "--out-of-range") == 0) {
		return runViolation(true);
	}
	if (argc > 1 && std::strcmp(argv[1], "--boundary") == 0) {
		return runViolation(false);
	}

	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// An MVPN past the end of the directory.
	{
		ChildResult r = runChild(argv, "--out-of-range");
		check(!WIFSIGNALED(r.status),
			"out-of-range MVPN: the process is not killed by a signal -- the failure is "
			"controlled, not an out-of-bounds access",
			WIFSIGNALED(r.status) ? ("killed by signal " + std::to_string(WTERMSIG(r.status))) : "");
		check(WIFEXITED(r.status) && WEXITSTATUS(r.status) != 127,
			"out-of-range MVPN: the child actually ran");
		check(r.err.find("GUARD-DID-NOT-FIRE") == std::string::npos,
			"out-of-range MVPN: execution does not fall through past the range check");
		check(r.err.find("Out-of-range MVPN") != std::string::npos,
			"out-of-range MVPN: the range guard reports it, naming the MVPN and the page");
		check(r.err.find("Inconsistency in the global translation directory") == std::string::npos,
			"out-of-range MVPN: the directory is never dereferenced -- the mismatch "
			"diagnostic, which comes after the indexing, does not appear");
		check(WIFEXITED(r.status) && WEXITSTATUS(r.status) == 1,
			"out-of-range MVPN: the child fails with the repository's error exit status 1",
			WIFEXITED(r.status) ? ("exit " + std::to_string(WEXITSTATUS(r.status))) : "");
	}

	// The highest index the directory actually owns must be accepted.
	{
		ChildResult r = runChild(argv, "--boundary");
		check(!WIFSIGNALED(r.status),
			"highest valid MVPN: the process is not killed by a signal",
			WIFSIGNALED(r.status) ? ("killed by signal " + std::to_string(WTERMSIG(r.status))) : "");
		check(r.err.find("Out-of-range MVPN") == std::string::npos,
			"highest valid MVPN (Total_translation_pages_no) is NOT refused -- it is the "
			"last entry the directory allocates and is reachable from the highest LPA");
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
