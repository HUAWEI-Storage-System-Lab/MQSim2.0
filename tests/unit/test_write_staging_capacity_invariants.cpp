// Write-staging capacity invariants, enforced strictly.
//
// An earlier write-staging implementation (DataCacheManagerFlashSimple's
// TURNED_OFF write path) documented and deliberately allowed a "bounded,
// self-draining" overflow: an oversized REQUEST's trailing transactions could
// transiently push staging_sram_occupied_bytes/staging_dram_occupied_bytes
// past their configured capacity, reasoned to be safe because it never grows
// across requests and drains once those specific transactions complete. A
// later review found this violates the approved finite-resource model: the
// configured capacity is supposed to be a hard ceiling, not a ceiling with a
// documented, request-bounded exception.
//
// The fix (DataCacheManagerFlashSimple::processNewUserRequest's TURNED_OFF
// branch) adds an admission DRY RUN before any reservation or dispatch:
// walk every transaction of the incoming request, in the same order and by
// the same SRAM-first/DRAM-overflow rule the real reservation pass uses,
// confirming the whole request fits without either counter ever exceeding
// its configured capacity. Two distinct failure reasons are handled
// differently: a single transaction whose own size exceeds BOTH configured
// capacities outright is a genuine configuration defect, rejected
// atomically (PRINT_ERROR) before touching any state; a request that would
// fit but does not right now (confirmed reachable directly, with Example
// 02's own unmodified write-only workload, via a host interface that
// fetches several requests off one admission check) is parked, untouched,
// in a small FIFO (deferred_write_requests_) and retried, in order, from
// the existing physical-completion release path -- not a new elaborate
// buffering architecture, just this one list.
//
// This test builds a real, minimal conventional (page-level) device via
// StorageSubsystemBuilder -- the same one every stream defaults to
// (Device_Level_Data_Caching_Mode defaults to TURNED_OFF) -- and drives the
// real production entry points only: DataCacheManagerBase::
// handleUserRequestArrivedSignal for admission, and the real TSU/PHY/engine
// run (Simulator->StartSimulation()) for physical completion and release,
// through the real handleTransactionServicedSignalFromPHY path. Peak
// occupancy is sampled directly from the private staging_sram_occupied_bytes/
// staging_dram_occupied_bytes counters (compiled with -fno-access-control,
// the established convention in this test suite for reaching a production
// object's own private state without widening any real accessor) immediately
// after each admission, which is the only point within one test step that
// occupancy can be at a new local peak (reservation is synchronous; nothing
// else mutates these counters between two of this test's own calls).
//
// Four scenarios:
//   A. An oversized host request (exceeds combined SRAM+DRAM capacity
//      outright) -- rejected explicitly, in a forked child (PRINT_ERROR
//      exits the process), before any admission or partial processing.
//   B. Multiple concurrent writes (several smaller requests admitted
//      back-to-back, pushing occupancy up to -- but never past -- capacity).
//   C. SRAM-only operation (no DRAM configured at all).
//   D. SRAM plus DRAM overflow (a request whose trailing transactions
//      spill into DRAM once SRAM is exactly full).
// Each of B/C/D additionally confirms zero outstanding reservations once the
// engine drains to physical quiescence, and that this is reached by real
// completion signals, not by this test manually clearing anything.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "DataCacheManagerFlashSimple.h"
#include "DeviceParameterSet.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "NVMTransactionFlashWR.h"
#include "UserRequest.h"
#include "HostInterfaceBase.h"
#include "Engine.h"

using SSD_Components::DataCacheManagerFlashSimple;
using SSD_Components::FTL;
using SSD_Components::HostInterfaceBase;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER DataCacheManagerFlashSimple::processNewUserRequest "
	"write_staging_capacity_invariants_task_m";

int failures = 0;

// StorageSubsystemBuilder wires the real device to a real HostInterfaceNVMe,
// whose InputStreamManagerNVMe::HandleServicedRequest expects every completed
// UserRequest to carry the submission-queue bookkeeping a request arriving
// through the real host-fetch path would have set up. This test injects
// synthetic requests directly into processNewUserRequest instead (the
// production entry point under test, not the host-fetch path above it, which
// is unrelated to the capacity invariant), so that bookkeeping is never
// populated -- confirmed directly to segfault (null deref in
// HandleServicedRequest) if the real host interface's broadcastUserRequestServicedSignal
// is reached. DataCacheManagerBase::SetHostInterface (public) swaps it for
// this harmless stub, once the device is fully built, before any request is
// delivered; nothing this test exercises depends on the real host interface.
class HostStub : public HostInterfaceBase
{
public:
	explicit HostStub(const std::string& id)
		: HostInterfaceBase(id, HostInterface_Types::NVME,
		                    /*max_logical_sector_address*/ 1u << 30,
		                    /*sectors_per_page*/ 8, /*cache*/ nullptr) {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	void ReportResultsInXML(std::string, Utils::XmlWriter&) override {}
};

void check(bool condition, const std::string& what, const std::string& detail = "")
{
	if (condition) {
		std::cout << "  PASS  " << what << std::endl;
	} else {
		std::cout << "  FAIL  " << what << std::endl;
		if (!detail.empty()) { std::cout << "          " << detail << std::endl; }
		++failures;
	}
}

const unsigned int kSectorsPerPage = 8;
const unsigned int kPageBytes = kSectorsPerPage * SECTOR_SIZE_IN_BYTE; // 4096

void resetDeviceStatics(unsigned int sram_capacity_bytes, unsigned int dram_capacity_bytes)
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Dynamic_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Enabled = false;
	DeviceParameterSet::Static_Wearleveling_Threshold = 100;
	DeviceParameterSet::Enabled_Preconditioning = false;
	DeviceParameterSet::NVMeFDPEnabled = false;
	DeviceParameterSet::Ideal_Mapping_Table = true;
	DeviceParameterSet::CMT_Capacity = 2097152;
	DeviceParameterSet::CMT_Sharing_Mode = SSD_Components::CMT_Sharing_Mode::SHARED;
	DeviceParameterSet::Address_Mapping = SSD_Components::Flash_Address_Mapping_Type::PAGE_LEVEL;
	DeviceParameterSet::Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
	DeviceParameterSet::Transaction_Scheduling_Policy = SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER;
	DeviceParameterSet::GC_Exec_Threshold = 0.05;
	DeviceParameterSet::GC_Block_Selection_Policy = SSD_Components::GC_Block_Selection_Policy_Type::GREEDY;
	DeviceParameterSet::Use_Copyback_for_GC = false;
	DeviceParameterSet::Preemptible_GC_Enabled = false;
	DeviceParameterSet::GC_Hard_Threshold = 0.005;
	DeviceParameterSet::Flash_Channel_Count = 1;
	DeviceParameterSet::Chip_No_Per_Channel = 1;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = 1;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = 2;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = 64;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = 64;
	DeviceParameterSet::Flash_Parameters.Page_Capacity = kPageBytes;
	DeviceParameterSet::Overprovisioning_Ratio = 0.0;
	DeviceParameterSet::Write_Staging_SRAM_Capacity = sram_capacity_bytes;
	DeviceParameterSet::Write_Staging_SRAM_Bandwidth_MBps = 8000;
	DeviceParameterSet::Write_Staging_DRAM_Capacity = dram_capacity_bytes;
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

FTL* buildDevice(unsigned int sram_capacity_bytes, unsigned int dram_capacity_bytes)
{
	resetDeviceStatics(sram_capacity_bytes, dram_capacity_bytes);
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	std::vector<StreamParameterSet> streams = oneStream();
	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) return nullptr;
	return dynamic_cast<FTL*>(device->GetFirmware());
}

// A write request of `pages` consecutive logical pages, starting at `lpa0`.
// Returned with physicalAddressDetermined left false, exactly as a freshly
// arrived host write looks -- AssignPpaAndDispatch (reached through
// processNewUserRequest) resolves placement itself.
UserRequest* makeWriteRequest(unsigned int pages, LPA_type lpa0, stream_id_type stream = 0)
{
	UserRequest* request = new UserRequest();
	request->streamId = stream;
	request->type = UserRequestType::WRITE;
	request->sizeInSectors = pages * kSectorsPerPage;
	request->sizeInByte = pages * kPageBytes;
	for (unsigned int i = 0; i < pages; i++) {
		NVM::FlashMemory::PhysicalPageAddress address;
		request->transactionList.push_back(new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO, stream, kPageBytes, lpa0 + i, NO_PPA, address,
			request, FDPPlacementIdentifierType(), 0, nullptr, 0xFF, /*timestamp*/ 1));
	}
	return request;
}

void deliver(DataCacheManagerFlashSimple* manager, UserRequest* request)
{
	// The real production entry point a host-interface-arrived write takes;
	// see DataCacheManagerBase::handleUserRequestArrivedSignal, which for a
	// WRITE does nothing but call processNewUserRequest directly.
	manager->handleUserRequestArrivedSignal(manager, request);
}

// A write delivered through processNewUserRequest reaches AssignPpaAndDispatch,
// which needs the real TSU/PHY/GC wiring that Engine::StartSimulation's own
// first pass (SetupTriggers, for every registered object, in registration
// order -- see docs/ENGINE_INITIALIZATION_DETERMINISM.md) sets up, BEFORE the
// engine's event loop ever runs. Delivering a write before that pass has run
// (i.e. directly in main(), before any Simulator->StartSimulation() call) is
// unsafe -- confirmed directly: it segfaults. Every write in this file is
// therefore delivered from inside a scheduled driver step, registered before
// Simulator->StartSimulation() is called, so it only ever runs after that
// first pass has completed; the same pattern test_zns_deferred_physical_erase.
// cpp's own ScriptDriver already established for an analogous need.
class ScriptDriver : public MQSimEngine::SimObject
{
public:
	ScriptDriver() : SimObject("write_staging.capacity.driver") {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override { if (OnStep) OnStep(); }
	std::function<void()> OnStep;
};

struct Occupancy { unsigned int sram; unsigned int dram; };

Occupancy sample(DataCacheManagerFlashSimple* manager)
{
	return { (unsigned int)manager->staging_sram_occupied_bytes,
	         (unsigned int)manager->staging_dram_occupied_bytes };
}

// ---------------------------------------------------------------------------
// Scenario A, negative half: run as a re-exec'd child, stdin from /dev/null
// so PRINT_ERROR's std::cin.get() does not block. Same pattern as the
// existing ZNS negative-half tests (e.g. test_zns_write_pointer_admission.cpp).
// ---------------------------------------------------------------------------
int runOversizedRequest()
{
	// SRAM capacity smaller than one page, no DRAM overflow: a single
	// kPageBytes transaction can NEVER be staged, regardless of how much
	// drains -- the HARD, genuinely-unsupported case (distinct from a
	// multi-page request that merely does not fit right now; see scenario E).
	FTL* ftl = buildDevice(/*sram*/ kPageBytes / 2, /*dram*/ 0);
	if (ftl == nullptr) { std::cerr << "BUILD-FAILED" << std::endl; return 3; }
	auto* manager = dynamic_cast<DataCacheManagerFlashSimple*>(ftl->Data_cache_manager);
	if (manager == nullptr) { std::cerr << "CAST-FAILED" << std::endl; return 3; }

	UserRequest* oversized = makeWriteRequest(1, /*lpa0*/ 0);
	deliver(manager, oversized);
	std::cout << "NO-ERROR-RAISED" << std::endl; // should never be reached
	return 0;
}

struct ChildResult { bool crashed_wrong; bool exited_1; std::string captured; };

ChildResult runChildAndCapture(const char* argv0, const char* which)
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
		execl(argv0, argv0, "--violate", which, (char*)nullptr);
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
		return runOversizedRequest();
	}

	std::cout << kTrigger << std::endl;

	// ---- A: an oversized request is rejected explicitly, atomically -------
	{
		auto r = runChildAndCapture(argv[0], "oversized");
		check(!r.crashed_wrong, "A: an oversized request's child did not crash abnormally");
		check(r.exited_1, "A: the child exited 1 (PRINT_ERROR), not 0", "captured=" + r.captured);
		check(r.captured.find("ERROR:") != std::string::npos &&
			r.captured.find("cannot be staged") != std::string::npos,
			"A: refused with its own distinct diagnostic text, before any reservation or dispatch",
			"captured=" + r.captured);
	}

	// ---- B: multiple concurrent writes, SRAM-only --------------------------
	{
		const unsigned int sram_cap = 3 * kPageBytes;
		FTL* ftl = buildDevice(sram_cap, /*dram*/ 0);
		check(ftl != nullptr, "B setup: device builds");
		if (ftl != nullptr) {
			auto* manager = dynamic_cast<DataCacheManagerFlashSimple*>(ftl->Data_cache_manager);
			check(manager != nullptr, "B setup: cache manager cast succeeds");
			if (manager != nullptr) {
				manager->SetHostInterface(new HostStub("hoststub.B"));
				ScriptDriver driver;
				Simulator->AddObject(&driver);
				driver.OnStep = [&]() {
					unsigned int peak_sram = 0, peak_dram = 0;
					for (unsigned int i = 0; i < 3; i++) {
						UserRequest* req = makeWriteRequest(1, /*lpa0*/ i);
						deliver(manager, req);
						Occupancy o = sample(manager);
						peak_sram = std::max(peak_sram, o.sram);
						peak_dram = std::max(peak_dram, o.dram);
						check(o.sram <= sram_cap,
							"B: SRAM occupancy never exceeds configured SRAM capacity after write " + std::to_string(i),
							"occupied=" + std::to_string(o.sram) + " capacity=" + std::to_string(sram_cap));
					}
					check(peak_sram == sram_cap,
						"B: three concurrent one-page writes against a three-page SRAM capacity "
						"reach exactly the configured capacity, not less (the invariant is a ceiling, "
						"not an early, overly conservative refusal)",
						"peak_sram=" + std::to_string(peak_sram) + " capacity=" + std::to_string(sram_cap));
					check(peak_dram == 0, "B: no DRAM is configured, so none is ever used");
				};
				Simulator->RegisterSimEvent(0, &driver);

				Simulator->StartSimulation();

				Occupancy final_o = sample(manager);
				check(final_o.sram == 0 && final_o.dram == 0,
					"B: outstanding reservations are zero at physical quiescence",
					"sram=" + std::to_string(final_o.sram) + " dram=" + std::to_string(final_o.dram));
				check(manager->staging_pool_of_transaction.empty(),
					"B: every reservation was released exactly once -- the per-transaction pool is empty",
					"remaining=" + std::to_string(manager->staging_pool_of_transaction.size()));
			}
		}
	}

	// ---- C: SRAM-only operation (ample capacity, no DRAM configured) ------
	{
		const unsigned int sram_cap = 4 * kPageBytes;
		FTL* ftl = buildDevice(sram_cap, /*dram*/ 0);
		check(ftl != nullptr, "C setup: device builds");
		if (ftl != nullptr) {
			auto* manager = dynamic_cast<DataCacheManagerFlashSimple*>(ftl->Data_cache_manager);
			if (manager != nullptr) {
				manager->SetHostInterface(new HostStub("hoststub.C"));
				ScriptDriver driver;
				Simulator->AddObject(&driver);
				Occupancy o{};
				driver.OnStep = [&]() {
					UserRequest* req = makeWriteRequest(2, /*lpa0*/ 10);
					deliver(manager, req);
					o = sample(manager);
					check(o.sram == 2 * kPageBytes && o.dram == 0,
						"C: both pages of a DRAM-less request are staged entirely in SRAM",
						"sram=" + std::to_string(o.sram) + " dram=" + std::to_string(o.dram));
					check(o.sram <= sram_cap, "C: SRAM occupancy never exceeds configured capacity");
				};
				Simulator->RegisterSimEvent(0, &driver);

				Simulator->StartSimulation();

				Occupancy final_o = sample(manager);
				check(final_o.sram == 0 && final_o.dram == 0,
					"C: outstanding reservations are zero at physical quiescence",
					"sram=" + std::to_string(final_o.sram) + " dram=" + std::to_string(final_o.dram));
				check(manager->staging_pool_of_transaction.empty(),
					"C: every reservation was released exactly once");
			}
		}
	}

	// ---- D: SRAM plus DRAM overflow ----------------------------------------
	{
		const unsigned int sram_cap = 1 * kPageBytes;
		const unsigned int dram_cap = 2 * kPageBytes;
		FTL* ftl = buildDevice(sram_cap, dram_cap);
		check(ftl != nullptr, "D setup: device builds");
		if (ftl != nullptr) {
			auto* manager = dynamic_cast<DataCacheManagerFlashSimple*>(ftl->Data_cache_manager);
			if (manager != nullptr) {
				manager->SetHostInterface(new HostStub("hoststub.D"));
				ScriptDriver driver;
				Simulator->AddObject(&driver);
				driver.OnStep = [&]() {
					// 3 pages: exactly fills SRAM (1 page) then spills exactly to
					// fill DRAM (2 pages) -- combined capacity, exactly, on purpose.
					UserRequest* req = makeWriteRequest(3, /*lpa0*/ 20);
					deliver(manager, req);
					Occupancy o = sample(manager);
					check(o.sram == sram_cap,
						"D: SRAM occupancy reaches exactly its configured capacity",
						"sram=" + std::to_string(o.sram) + " capacity=" + std::to_string(sram_cap));
					check(o.dram == dram_cap,
						"D: the overflow reaches exactly the configured DRAM capacity",
						"dram=" + std::to_string(o.dram) + " capacity=" + std::to_string(dram_cap));
					check(o.sram <= sram_cap, "D: SRAM occupancy never exceeds configured SRAM capacity");
					check(o.dram <= dram_cap, "D: DRAM occupancy never exceeds configured DRAM capacity");
					check(o.sram + o.dram <= sram_cap + dram_cap,
						"D: combined occupancy never exceeds combined capacity");
				};
				Simulator->RegisterSimEvent(0, &driver);

				Simulator->StartSimulation();

				Occupancy final_o = sample(manager);
				check(final_o.sram == 0 && final_o.dram == 0,
					"D: outstanding reservations are zero at physical quiescence",
					"sram=" + std::to_string(final_o.sram) + " dram=" + std::to_string(final_o.dram));
				check(manager->staging_pool_of_transaction.empty(),
					"D: every reservation was released exactly once");
			}
		}
	}

	// ---- E: a request that does not fit right now is deferred, not
	// rejected, and completes once the first one drains -- the transient
	// case confirmed reachable directly against Example 02's own unmodified
	// write-only workload (a host interface fetching several requests off
	// one admission check). ----
	{
		const unsigned int sram_cap = 1 * kPageBytes;
		FTL* ftl = buildDevice(sram_cap, /*dram*/ 0);
		check(ftl != nullptr, "E setup: device builds");
		if (ftl != nullptr) {
			auto* manager = dynamic_cast<DataCacheManagerFlashSimple*>(ftl->Data_cache_manager);
			if (manager != nullptr) {
				manager->SetHostInterface(new HostStub("hoststub.E"));
				ScriptDriver driver;
				Simulator->AddObject(&driver);
				driver.OnStep = [&]() {
					UserRequest* first = makeWriteRequest(1, /*lpa0*/ 30);
					deliver(manager, first);
					Occupancy after_first = sample(manager);
					check(after_first.sram == sram_cap,
						"E: the first one-page write fills the SRAM capacity exactly",
						"sram=" + std::to_string(after_first.sram));

					UserRequest* second = makeWriteRequest(1, /*lpa0*/ 31);
					deliver(manager, second);
					Occupancy after_second = sample(manager);
					check(after_second.sram == sram_cap,
						"E: the second write, which does not fit yet, reserves nothing -- "
						"occupancy is unchanged, not exceeded",
						"sram=" + std::to_string(after_second.sram));
					check(manager->deferred_write_requests_.size() == 1,
						"E: the second write is parked, in order, rather than rejected",
						"deferred=" + std::to_string(manager->deferred_write_requests_.size()));
				};
				Simulator->RegisterSimEvent(0, &driver);

				Simulator->StartSimulation();

				Occupancy final_o = sample(manager);
				check(final_o.sram == 0 && final_o.dram == 0,
					"E: both writes eventually drain to zero outstanding reservations",
					"sram=" + std::to_string(final_o.sram));
				check(manager->deferred_write_requests_.empty(),
					"E: the deferred queue itself drains to empty once the first write completed "
					"and the retry succeeded");
				check(manager->staging_pool_of_transaction.empty(),
					"E: every reservation -- the first write's and the retried second one's -- "
					"was released exactly once");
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
