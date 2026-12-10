// Focused linked test: a component signal must reach the instance that
// registered for it, and only that instance.
//
// The builder constructs one complete FTL stack per SSD device, so two schedulers,
// two controllers, two cache managers and two address mapping units are alive at
// the same time in any multi-device configuration.  Each of those components
// registers a handler with its own controller or host interface.  Because the
// handler is a plain function pointer it cannot capture anything, so the
// registration has to carry the owning instance with it; every registration in
// production now passes `this` and every handler recovers its owner from that
// context.
//
// Before that, each of the five classes kept a `static X* _my_instance` assigned
// in its constructor, and the handlers reached their state through it.  With one
// device that pointer happens to be the only instance and nothing is visibly
// wrong.  With two devices it names whichever device the builder constructed
// last, so a chip-idle signal raised by device 0's controller drove device 1's
// scheduler.  This test therefore keeps two instances alive simultaneously - one
// instance can never distinguish the two designs.
//
// It exercises two independent signal families, one per direction of the defect:
//
//   NVMPHYONFI's channel-idle signal, whose consumer is TSUBase.  Each harness
//   counts the transactions it was asked to service, and the production
//   broadcast is what delivers the signal.  The chip-idle signal shares this
//   registration, and is left to the end-to-end runs because its handler walks
//   a chip model this test deliberately does not build.
//
//   HostInterfaceBase's user-request-arrived signal, whose consumer is
//   DataCacheManagerBase.  Two cache managers, each bound to its own host
//   interface, register through the production DataCacheManagerBase::
//   SetupTriggers, and the test asserts a request arriving at one interface is
//   processed by that interface's own manager.  Driving the real consumer is
//   what makes this half sensitive: the handler list itself is a per-instance
//   member, so only a consumer that recovers its owner from a static pointer
//   can get this wrong, and only the real consumer can exhibit that.
//
// Everything runs through the production registration and broadcast functions.
// The test subclasses exist only to reach a protected registration point from a
// derived context and to record what arrived; no production access level is
// widened and no signal logic is restated here.

#include <iostream>
#include <string>
#include <vector>

#include "TSUBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "Stats.h"
#include "HostInterfaceBase.h"
#include "DataCacheManagerBase.h"
#include "CachingMode.h"
#include "UserRequest.h"
#include "Host_Interface_Defs.h"
#include "FlashTypes.h"
#include "../sim/SimEvent.h"
#include "XMLWriter.h"
#include "../sim/Engine.h"

using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::TSUBase;
using SSD_Components::UserRequest;
using SSD_Components::Flash_Scheduling_Type;
using NVM::FlashMemory::FlashChip;

namespace {

// Components record into the counters of the device they serve, and in
// production the SSDDevice owns them.  Nothing here reads them, so one
// standing instance at file scope - which outlives every stub below - is
// all the constructors need.
SSD_Components::DeviceStats device_stats;


const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER component callbacks owning_instance_isolation";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// ---------------------------------------------------------------------------
// Controller and scheduler pair
// ---------------------------------------------------------------------------

// Exposes the protected broadcast so a test can raise the signal the production
// code raises when a chip or channel goes idle.  Nothing else is changed.
class ControllerStub : public NVMPHYONFINVDDR2
{
public:
	explicit ControllerStub(const std::string& id)
		: NVMPHYONFINVDDR2(id, nullptr, 1, 1, 1, 4, device_stats) {}

	FlashChip* GetChip(flash_channel_ID_type, flash_chip_ID_type) override
	{
		return nullptr;
	}

	SSD_Components::BusChannelStatus GetChannelStatus(flash_channel_ID_type) override
	{
		// Reported BUSY so the scheduler stops after recording the signal
		// instead of walking a chip model this test does not build.
		return SSD_Components::BusChannelStatus::BUSY;
	}

	void RaiseChannelIdle(flash_channel_ID_type channel) { broadcastChannelIdleSignal(channel); }
};

// Records which scheduler instance the signal actually reached.  The recording
// happens in an override of the production hook the idle handlers call, so the
// path under test is the production dispatch and not a test-owned shortcut.
class SchedulerHarness : public TSUBase
{
public:
	SchedulerHarness(const std::string& id, ControllerStub* controller, int tag)
		: TSUBase(id, nullptr, controller,
		          Flash_Scheduling_Type::OUT_OF_ORDER,
		          Flash_Technology_Type::SLC,
		          /*Channel_no*/ 1, /*chipsPerChannel*/ 1,
		          /*DieNoPerChip*/ 1, /*PlaneNoPerDie*/ 4,
		          /*eraseSuspensionEnabled*/ false,
		          /*programSuspensionEnabled*/ false,
		          /*oneShotProgrammingEnabled*/ false,
		          0, 0, 0),
		  Tag(tag) {}

	void Schedule() override { ++ScheduleCalls; }
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}

	void Register() { SetupTriggers(); }

	int Tag;
	int ServiceCalls = 0;
	int ScheduleCalls = 0;

protected:
	bool serviceReadTransaction(FlashChip*) override { ++ServiceCalls; return true; }
	bool serviceWriteTransaction(FlashChip*) override { return false; }
	bool serviceEraseTransaction(FlashChip*) override { return false; }
};

// ---------------------------------------------------------------------------
// Host interface and cache-manager pair
// ---------------------------------------------------------------------------

// Exposes the protected broadcast; HostInterfaceBase is otherwise abstract only
// in the parts this test does not touch.
class HostInterfaceStub : public SSD_Components::HostInterfaceBase
{
public:
	explicit HostInterfaceStub(const std::string& id)
		: HostInterfaceBase(id, HostInterface_Types::NVME,
		                    /*max_logical_sector_address*/ 1024,
		                    /*sectors_per_page*/ 8,
		                    /*cache*/ nullptr) {}

	void RaiseUserRequestArrived(UserRequest* request)
	{
		broadcastUserRequestArrivalSignal(request);
	}

	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	void ReportResultsInXML(std::string, Utils::XmlWriter&) override {}
};

// The real consumer of the arrival signal, with the one pure virtual the
// production handler ends up calling recorded instead of implemented.
class CacheManagerHarness : public SSD_Components::DataCacheManagerBase
{
public:
	CacheManagerHarness(const std::string& id, HostInterfaceStub* host,
	                    const std::vector<SSD_Components::Caching_Mode>& modes)
		: DataCacheManagerBase(id, host, nullptr,
		                       /*dram_row_size*/ 8192, /*dram_data_rate*/ 2133,
		                       /*dram_busrt_size*/ 8, /*tRCD*/ 14, /*tCL*/ 14, /*tRP*/ 14,
		                       modes, SSD_Components::Cache_Sharing_Mode::SHARED,
		                       /*stream_count*/ 1) {}

	void DoWarmup(std::vector<Utils::WorkloadStatistics*>) override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}

	void Register() { SetupTriggers(); }

	std::vector<UserRequest*> Processed;

protected:
	void processNewUserRequest(UserRequest* user_request) override
	{
		Processed.push_back(user_request);
	}
};

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// -----------------------------------------------------------------------
	// Two controller/scheduler pairs alive at the same time.
	// -----------------------------------------------------------------------
	ControllerStub controller_a("isolation.controller.a");
	ControllerStub controller_b("isolation.controller.b");
	SchedulerHarness scheduler_a("isolation.scheduler.a", &controller_a, 0);
	SchedulerHarness scheduler_b("isolation.scheduler.b", &controller_b, 1);

	// Registration order matters to the defect: under the old design the
	// last-constructed scheduler won every signal, so B registers last here.
	scheduler_a.Register();
	scheduler_b.Register();

	controller_a.RaiseChannelIdle(0);
	check(scheduler_a.ServiceCalls == 1,
	      "controller A's channel-idle signal reached scheduler A");
	check(scheduler_b.ServiceCalls == 0,
	      "controller A's channel-idle signal did not reach scheduler B");

	controller_b.RaiseChannelIdle(0);
	check(scheduler_a.ServiceCalls == 1,
	      "controller B's channel-idle signal did not reach scheduler A again");
	check(scheduler_b.ServiceCalls == 1,
	      "controller B's channel-idle signal reached scheduler B");

	// -----------------------------------------------------------------------
	// Two host interfaces alive at the same time.
	// -----------------------------------------------------------------------
	HostInterfaceStub host_a("isolation.host.a");
	HostInterfaceStub host_b("isolation.host.b");
	const std::vector<SSD_Components::Caching_Mode> modes_a{ SSD_Components::Caching_Mode::TURNED_OFF };
	const std::vector<SSD_Components::Caching_Mode> modes_b{ SSD_Components::Caching_Mode::TURNED_OFF };
	CacheManagerHarness cache_a("isolation.cache.a", &host_a, modes_a);
	CacheManagerHarness cache_b("isolation.cache.b", &host_b, modes_b);
	cache_a.Register();
	cache_b.Register();

	UserRequest request_a;
	UserRequest request_b;
	host_a.RaiseUserRequestArrived(&request_a);
	host_b.RaiseUserRequestArrived(&request_b);

	check(cache_a.Processed.size() == 1 && cache_a.Processed[0] == &request_a,
	      "host interface A's arrival signal was processed by cache manager A, with its own request");
	check(cache_b.Processed.size() == 1 && cache_b.Processed[0] == &request_b,
	      "host interface B's arrival signal was processed by cache manager B, with its own request");

	std::cout << "  scheduler_a_services=" << scheduler_a.ServiceCalls
	          << " scheduler_b_services=" << scheduler_b.ServiceCalls
	          << " cache_a_processed=" << cache_a.Processed.size()
	          << " cache_b_processed=" << cache_b.Processed.size() << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
