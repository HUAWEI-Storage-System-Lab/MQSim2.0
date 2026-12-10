// Focused linked test: a host interface's owning pointers have a defined value
// from the moment it exists.
//
// `HostInterfaceBase` declared
//
//     InputStreamManagerBase* input_stream_manager;
//     RequestFetchUnitBase* request_fetch_unit;
//
// with no initialiser, and its constructor assigned neither.  The NVMe, SATA and
// DPU interfaces create both in their own constructor bodies, so in the
// simulator they are set a moment later - but the base exposes
// `GetInputStreamManager()`, guards a dereference with
// `if (input_stream_manager)`, and deletes both unconditionally in its
// destructor.  For any interface that does not create them - every test double
// in this repository, and any future subclass - all three read whatever the
// storage happened to contain.
//
// Measured on the parent commit, constructing into storage filled with 0xCD so
// that "indeterminate" is visible rather than a matter of luck:
//
//     GetInputStreamManager() on a fresh interface: 0xcdcdcdcdcdcdcdcd
//     the null guard in NotifyUserRequestServiced sees it as: non-null
//
//     AddressSanitizer: SEGV  HostInterfaceBase.h:156
//         in HostInterfaceBase::NotifyUserRequestServiced        <- the guarded call
//     AddressSanitizer: SEGV  HostInterfaceBase.cpp:49
//         in HostInterfaceBase::~HostInterfaceBase                <- delete input_stream_manager
//
// Both pointers now start null, so the accessor answers null, the guard means
// what it says, and `delete nullptr` is a no-op.  What this test asserts is that
// invariant at both ends: before assignment null, after assignment a manager that
// is released exactly once - and that the NVMe and SATA interfaces still create
// and own theirs.
//
// The poisoned-storage construction is what makes the first half deterministic:
// an object built in memory whose bytes are known shows exactly what the
// constructor left behind.

#include <cstring>
#include <iostream>
#include <new>
#include <string>

#include "HostInterfaceBase.h"
#include "HostInterfaceNVMe.h"
#include "HostInterfaceSATA.h"
#include "UserRequest.h"
#include "../sim/Engine.h"

using SSD_Components::HostInterfaceBase;
using SSD_Components::HostInterfaceNVMe;
using SSD_Components::HostInterfaceSATA;
using SSD_Components::InputStreamManagerBase;
using SSD_Components::UserRequest;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER HostInterfaceBase owning_pointers_start_null";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// A host interface that creates neither owning object: the shape every test
// double here has, and the shape the base must survive.
class Stub : public HostInterfaceBase
{
public:
	explicit Stub(const std::string& id)
		: HostInterfaceBase(id, HostInterface_Types::NVME,
		                    /*max_logical_sector_address*/ 1024,
		                    /*sectors_per_page*/ 8, /*cache*/ nullptr) {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	void ReportResultsInXML(std::string, Utils::XmlWriter&) override {}
};

// Counts its own destruction, so "released exactly once" is a number rather than
// an absence of a crash.
int stream_manager_destructions = 0;

class CountingStreamManager : public InputStreamManagerBase
{
public:
	explicit CountingStreamManager(HostInterfaceBase* host) : InputStreamManagerBase(host) {}
	~CountingStreamManager() override { ++stream_manager_destructions; }
	void HandleNewArrivedRequest(UserRequest*) override {}
	void HandleArrivedWriteData(UserRequest*) override {}
	void HandleServicedRequest(UserRequest* request) override { Serviced.push_back(request); }

	std::vector<UserRequest*> Serviced;

protected:
	// The fourth pure virtual; nothing here segments a request.
	void segmentUserRequest(UserRequest*) override {}
};

// An interface that owns one of those, assigned exactly the way the production
// interfaces assign theirs: in the derived constructor body.
class StubWithManager : public HostInterfaceBase
{
public:
	explicit StubWithManager(const std::string& id)
		: HostInterfaceBase(id, HostInterface_Types::NVME, 1024, 8, nullptr)
	{
		input_stream_manager = new CountingStreamManager(this);
	}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	void ReportResultsInXML(std::string, Utils::XmlWriter&) override {}
};

// Storage with known bytes, so that an uninitialised member is visible as those
// bytes rather than as whatever the allocator last left there.
template <typename T>
struct PoisonedStorage
{
	PoisonedStorage() { std::memset(bytes, 0xCD, sizeof(bytes)); }
	void* Address() { return static_cast<void*>(bytes); }
	alignas(T) unsigned char bytes[sizeof(T)];
};

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A. default state -----------------------------------------------------
	{
		PoisonedStorage<Stub> storage;
		Stub* stub = new (storage.Address()) Stub("host.default");
		check(stub->GetInputStreamManager() == nullptr,
		      "a freshly constructed interface reports no input stream manager, "
		      "not the bytes that were in its storage");
		stub->~Stub();
	}

	// --- E. the null guard means what it says --------------------------------
	//
	// NotifyUserRequestServiced is `if (input_stream_manager) …->HandleServicedRequest(request)`.
	// With no manager it must do nothing; with one it must call through.
	{
		PoisonedStorage<Stub> storage;
		Stub* stub = new (storage.Address()) Stub("host.guard");
		UserRequest request;
		stub->NotifyUserRequestServiced(&request);
		check(true, "notifying a serviced request on an interface with no manager is a no-op");
		stub->~Stub();
	}
	{
		StubWithManager owner("host.guard.owner");
		UserRequest request;
		owner.NotifyUserRequestServiced(&request);
		auto* manager = static_cast<CountingStreamManager*>(owner.GetInputStreamManager());
		check(manager != nullptr, "an interface that created a manager reports it");
		check(manager->Serviced.size() == 1 && manager->Serviced[0] == &request,
		      "and the guarded call reaches that manager");
	}

	// --- B. destruction without assignment -----------------------------------
	{
		PoisonedStorage<Stub> storage;
		Stub* stub = new (storage.Address()) Stub("host.destroy.poisoned");
		stub->~Stub();
		check(true, "destroying an interface that created neither owning object is safe, "
		            "even when its storage was not zero");
	}
	{
		delete new Stub("host.destroy.heap");
		check(true, "and the same on the heap");
	}

	// --- F. destruction after assignment releases exactly once ----------------
	{
		stream_manager_destructions = 0;
		{
			StubWithManager owner("host.release");
			check(owner.GetInputStreamManager() != nullptr, "the manager is there while the interface is");
		}
		check(stream_manager_destructions == 1,
		      "the manager was released exactly once (" + std::to_string(stream_manager_destructions)
		      + " destructions)");
	}

	// --- C. the NVMe interface still creates and owns its manager -------------
	{
		HostInterfaceNVMe nvme("host.nvme",
		                       /*max_logical_sector_address*/ 1024 * 1024,
		                       /*submission_queue_depth*/ 64, /*completion_queue_depth*/ 64,
		                       /*no_of_input_streams*/ 1, /*queue_fetch_size*/ 64,
		                       /*sectors_per_page*/ 8, /*cache*/ nullptr, /*fdpEnabled*/ false);
		check(nvme.GetInputStreamManager() != nullptr,
		      "an NVMe host interface has its input stream manager after construction");
		check(nvme.GetInputStreamManager()->GetInputStreamCount() == 0,
		      "with no streams created yet");
	}

	// --- D. the SATA interface still creates and owns its manager -------------
	{
		HostInterfaceSATA sata("host.sata", /*ncq_depth*/ 32,
		                       /*max_logical_sector_address*/ 1024 * 1024,
		                       /*sectors_per_page*/ 8, /*cache*/ nullptr);
		check(sata.GetInputStreamManager() != nullptr,
		      "a SATA host interface has its input stream manager after construction");
	}

	// Both of the above were destroyed at the end of their scopes; reaching here
	// is the statement that those destructions were clean.
	check(true, "the NVMe and SATA interfaces were destroyed without incident");

	std::cout << "  poisoned_byte=0xCD sizeof_stub=" << sizeof(Stub) << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
