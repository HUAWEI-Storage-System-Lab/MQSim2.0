// Focused linked test: a cache manager acts on its own stream caching modes.
//
// `DataCacheManagerBase::caching_mode_per_input_stream` was a class-static
// `Caching_Mode*`, and every constructor did
//
//     this->caching_mode_per_input_stream = new Caching_Mode[stream_count];
//
// on that static.  So each new cache manager replaced the modes every other
// manager was already reading, and leaked the array it replaced.
// `StorageSubsystemBuilder::buildSSDDevice` builds one cache manager per device,
// inside the loop over `SSD_Device_Count`, which means the **last** device
// constructed decided the caching mode for all of them.
//
// Measured on the parent commit, with a manager configured WRITE_CACHE and one
// page of cache, driven through its production paths:
//
//     A configured WRITE_CACHE; accepts more IO before any write: yes
//     after one cached write, A accepts more IO: no
//     after the write was serviced, A accepts more IO: yes      <- A alone
//
//     A configured WRITE_CACHE; accepts more IO before any write: yes
//     after one cached write, A accepts more IO: no
//     (manager B, configured TURNED_OFF, now exists)
//     after the write was serviced, A accepts more IO: no       <- A with B alive
//
// In the second run A never released the cache slot the completed write had
// occupied, because it took TURNED_OFF - B's mode - and TURNED_OFF has nothing
// to release.  A cache manager's decision depended on a device it does not
// serve.
//
// What this test asserts is the property that violates: the mode a manager acts
// on is the mode it was configured with, whatever other managers exist, in
// whatever order they were built, and whether or not they still exist.  It goes
// through production entry points only - the user-request-arrived handler and
// the PHY's transaction-serviced signal - and observes `CanAcceptMoreUserIO`,
// which the host interface itself calls to decide whether to fetch more work.

#include <iostream>
#include <string>
#include <vector>

#include "DataCacheManagerFlashSimple.h"
#include "HostInterfaceBase.h"
#include "NVMPHYONFINVDDR2.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "UserRequest.h"
#include "../sim/Engine.h"

using SSD_Components::Cache_Sharing_Mode;
using SSD_Components::Caching_Mode;
using SSD_Components::DataCacheManagerFlashSimple;
using SSD_Components::DeviceStats;
using SSD_Components::HostInterfaceBase;
using SSD_Components::NVMPHYONFI;
using SSD_Components::NVMPHYONFINVDDR2;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::UserRequest;
using SSD_Components::UserRequestType;

namespace {

const char* const kTriggerLine =
	"MQSIM-UNIT-TRIGGER DataCacheManagerBase caching_mode_is_instance_owned";

int failures = 0;

void check(bool condition, const std::string& what)
{
	if (!condition) {
		std::cout << "  FAIL  " << what << std::endl;
		++failures;
	}
}

// A device's counters, for the PHY stubs.  One is enough: nothing here reads them.
DeviceStats phy_stats;

// The cache manager's constructor keeps a host interface and its SetupTriggers
// registers with it, so one is needed; nothing in this test drives the host
// side.  These are deliberately never destroyed - see makeHost below.
class HostStub : public HostInterfaceBase
{
public:
	explicit HostStub(const std::string& id)
		: HostInterfaceBase(id, HostInterface_Types::NVME,
		                    /*max_logical_sector_address*/ 1024,
		                    /*sectors_per_page*/ 8, /*cache*/ nullptr) {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	void ReportResultsInXML(std::string, Utils::XmlWriter&) override {}
};

// `~HostInterfaceBase` deletes an `input_stream_manager` that its constructor
// never initialises - only the NVMe and SATA interfaces assign it - so a stub
// that does not create one cannot be destroyed.  Leaked on purpose, and
// recorded as a separate defect in this fix's report.
HostStub* makeHost(const std::string& id) { return new HostStub(id); }

// Exposes the protected serviced-transaction broadcast: this is how the PHY
// tells a cache manager that one of its transactions reached the flash.
class PhyStub : public NVMPHYONFINVDDR2
{
public:
	explicit PhyStub(const std::string& id)
		: NVMPHYONFINVDDR2(id, nullptr, 1, 1, 1, 1, phy_stats) {}
	void DeliverServiced(NVMTransactionFlash* transaction)
	{
		broadcastTransactionServicedSignal(transaction);
	}
};

const unsigned int kSectorsPerPage = 8;
const unsigned int kPageBytes = kSectorsPerPage * SECTOR_SIZE_IN_BYTE;

// A real DataCacheManagerFlashSimple, with the production user-request entry
// point exposed.  `handleUserRequestArrivedSignal` is protected on
// DataCacheManagerBase and dispatches to the real `processNewUserRequest`, so no
// production access level is widened and no part of the cache logic is restated.
class ManagerUnderTest : public DataCacheManagerFlashSimple
{
public:
	ManagerUnderTest(const std::string& id, HostInterfaceBase* host, NVMPHYONFI* phy,
		const std::vector<Caching_Mode>& modes, unsigned int streams, unsigned int pages_of_cache)
		: DataCacheManagerFlashSimple(id, host, /*firmware*/ nullptr, phy,
			/*total capacity*/ pages_of_cache * kPageBytes,
			/*dram_row_size*/ 8192, /*dram_data_rate*/ 2133, /*dram_busrt_size*/ 8,
			/*tRCD*/ 14, /*tCL*/ 14, /*tRP*/ 14,
			modes, Cache_Sharing_Mode::SHARED, streams, kSectorsPerPage,
			/*back pressure depth*/ 1024,
			/*writeback watermarks*/ 0.9, 0.5,
			/*write-staging SRAM capacity*/ 2 * 1024 * 1024, /*SRAM bandwidth MBps*/ 8000,
			/*write-staging DRAM capacity*/ 0) {}

	void DeliverUserRequest(UserRequest* request) { handleUserRequestArrivedSignal(this, request); }

	// The modes this manager holds, for the length assertion.  A derived class
	// may read its own protected state; this is not a new production accessor.
	std::size_t ModeCount() const { return caching_mode_per_input_stream.size(); }
	Caching_Mode ModeOf(unsigned int stream) const { return caching_mode_per_input_stream[stream]; }
};

// One page-sized write, through the production arrival handler.  With
// WRITE_CACHE the page lands in this manager's cache and occupies it.
UserRequest* writeOnePage(ManagerUnderTest& manager, stream_id_type stream, LPA_type lpa)
{
	UserRequest* request = new UserRequest();
	request->streamId = stream;
	request->type = UserRequestType::WRITE;
	request->sizeInSectors = kSectorsPerPage;
	request->sizeInByte = kPageBytes;
	NVM::FlashMemory::PhysicalPageAddress address;
	request->transactionList.push_back(new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO, stream, kPageBytes, lpa, NO_PPA, address, request,
		FDPPlacementIdentifierType(), 0, nullptr, 0xFF, /*timestamp*/ 1));
	manager.DeliverUserRequest(request);
	return request;
}

// The writeback of that page reaching the flash.  CACHE is the source the
// WRITE_CACHE path itself gives its writebacks, and it is the source that skips
// the USERIO-only statistics broadcast, which needs a host-side stream manager
// this test has none of.
void servicePageWriteback(PhyStub& phy, stream_id_type stream, LPA_type lpa)
{
	NVM::FlashMemory::PhysicalPageAddress address;
	phy.DeliverServiced(new NVMTransactionFlashWR(
		Transaction_Source_Type::CACHE, stream, kPageBytes, lpa, NO_PPA, address,
		/*user request*/ nullptr, FDPPlacementIdentifierType(), 0, nullptr, 0xFF,
		/*timestamp*/ 1));
}

// A manager configured WRITE_CACHE with exactly one page of cache: it accepts
// work, refuses once that page is dirty, and accepts again only if it acts on
// WRITE_CACHE when the writeback completes.  TURNED_OFF has no cached page to
// release, so a manager that took TURNED_OFF from somewhere else stays refusing.
void checkWriteCacheCycle(ManagerUnderTest& manager, PhyStub& phy, const std::string& label,
	stream_id_type stream = 0, LPA_type lpa = 42)
{
	check(manager.CanAcceptMoreUserIO(), label + ": accepts work with an empty cache");
	writeOnePage(manager, stream, lpa);
	check(!manager.CanAcceptMoreUserIO(),
	      label + ": refuses work once its one page of cache holds the write");
	servicePageWriteback(phy, stream, lpa);
	check(manager.CanAcceptMoreUserIO(),
	      label + ": accepts work again once the writeback completed, which is what "
	      "WRITE_CACHE does and TURNED_OFF does not");
}

const std::vector<Caching_Mode> kWriteCache(4, Caching_Mode::WRITE_CACHE);
const std::vector<Caching_Mode> kTurnedOff(4, Caching_Mode::TURNED_OFF);

} // namespace

int main()
{
	std::cout << kTriggerLine << std::endl;
	std::cout.flush();

	// --- A / F. one manager, through its production paths --------------------
	{
		PhyStub phy("cache.single.phy");
		ManagerUnderTest only("cache.single", makeHost("cache.single.host"), &phy,
		                      kWriteCache, /*streams*/ 1, /*pages*/ 1);
		only.SetupTriggers();
		check(only.ModeCount() == 1, "a one-stream manager holds one mode");
		check(only.ModeOf(0) == Caching_Mode::WRITE_CACHE, "and it is the one it was given");
		checkWriteCacheCycle(only, phy, "single manager");
	}

	// --- B. two managers, different modes ------------------------------------
	{
		PhyStub phy_a("cache.ab.phy.a"), phy_b("cache.ab.phy.b");
		ManagerUnderTest a("cache.ab.a", makeHost("cache.ab.host.a"), &phy_a,
		                   kWriteCache, 1, 1);
		a.SetupTriggers();

		check(a.CanAcceptMoreUserIO(), "A accepts work with an empty cache");
		writeOnePage(a, 0, 42);
		check(!a.CanAcceptMoreUserIO(), "A refuses work once its page is cached");

		// B exists from here on, configured the other way.
		ManagerUnderTest b("cache.ab.b", makeHost("cache.ab.host.b"), &phy_b,
		                   kTurnedOff, 1, 1);
		b.SetupTriggers();
		check(b.ModeOf(0) == Caching_Mode::TURNED_OFF, "B holds the mode it was given");
		check(a.ModeOf(0) == Caching_Mode::WRITE_CACHE, "and A still holds its own");

		servicePageWriteback(phy_a, 0, 42);
		check(a.CanAcceptMoreUserIO(),
		      "A released its cached page when the writeback completed, so it acted on "
		      "WRITE_CACHE and not on B's TURNED_OFF");

		// B's own state is its own: it cached nothing, so it accepts, and a
		// writeback it never issued changes nothing for it.
		check(b.CanAcceptMoreUserIO(), "B accepts work");
		servicePageWriteback(phy_b, 0, 99);
		check(b.CanAcceptMoreUserIO(), "and still does after a serviced writeback");
	}

	// --- D. reverse construction order ---------------------------------------
	{
		PhyStub phy_a("cache.ba.phy.a"), phy_b("cache.ba.phy.b");
		ManagerUnderTest b("cache.ba.b", makeHost("cache.ba.host.b"), &phy_b,
		                   kTurnedOff, 1, 1);
		b.SetupTriggers();
		ManagerUnderTest a("cache.ba.a", makeHost("cache.ba.host.a"), &phy_a,
		                   kWriteCache, 1, 1);
		a.SetupTriggers();
		check(b.ModeOf(0) == Caching_Mode::TURNED_OFF && a.ModeOf(0) == Caching_Mode::WRITE_CACHE,
		      "built the other way round, each manager still holds its own mode");
		checkWriteCacheCycle(a, phy_a, "B-then-A: the WRITE_CACHE manager");
	}

	// --- C. different stream counts ------------------------------------------
	//
	// A services four streams and B one.  A is then asked about stream 3, which
	// does not exist on B: with one shared array sized by whichever manager was
	// built last, that read was three entries past the end of B's array.
	{
		PhyStub phy_a("cache.counts.phy.a"), phy_b("cache.counts.phy.b");
		ManagerUnderTest a("cache.counts.a", makeHost("cache.counts.host.a"), &phy_a,
		                   kWriteCache, /*streams*/ 4, /*pages*/ 1);
		a.SetupTriggers();
		ManagerUnderTest b("cache.counts.b", makeHost("cache.counts.host.b"), &phy_b,
		                   kTurnedOff, /*streams*/ 1, /*pages*/ 1);
		b.SetupTriggers();

		check(a.ModeCount() == 4, "the four-stream manager holds four modes");
		check(b.ModeCount() == 1, "the one-stream manager holds one");
		check(a.ModeOf(3) == Caching_Mode::WRITE_CACHE,
		      "and the four-stream manager answers for its own stream 3");

		// Exercised, not only read: the same cycle on stream 3.
		checkWriteCacheCycle(a, phy_a, "four-stream manager on stream 3", /*stream*/ 3, /*lpa*/ 4242);
	}

	// --- E. destruction order ------------------------------------------------
	{
		PhyStub phy_a("cache.d1.phy.a"), phy_b("cache.d1.phy.b");
		ManagerUnderTest a("cache.d1.a", makeHost("cache.d1.host.a"), &phy_a, kWriteCache, 1, 1);
		a.SetupTriggers();
		{
			ManagerUnderTest b("cache.d1.b", makeHost("cache.d1.host.b"), &phy_b, kTurnedOff, 1, 1);
			b.SetupTriggers();
		}
		check(a.ModeOf(0) == Caching_Mode::WRITE_CACHE,
		      "destroying the other manager leaves this one's mode alone");
		checkWriteCacheCycle(a, phy_a, "the survivor of a destroyed TURNED_OFF manager");
	}
	{
		PhyStub phy_a("cache.d2.phy.a"), phy_b("cache.d2.phy.b");
		ManagerUnderTest b("cache.d2.b", makeHost("cache.d2.host.b"), &phy_b, kTurnedOff, 1, 1);
		b.SetupTriggers();
		{
			ManagerUnderTest a("cache.d2.a", makeHost("cache.d2.host.a"), &phy_a, kWriteCache, 1, 1);
			a.SetupTriggers();
			checkWriteCacheCycle(a, phy_a, "the WRITE_CACHE manager destroyed first");
		}
		check(b.ModeOf(0) == Caching_Mode::TURNED_OFF,
		      "and the surviving TURNED_OFF manager still holds its own mode");
		check(b.CanAcceptMoreUserIO(), "and still accepts work");
	}

	// --- six managers of alternating configuration, all alive ----------------
	{
		std::vector<PhyStub*> phys;
		std::vector<ManagerUnderTest*> managers;
		for (unsigned int i = 0; i < 6; i++) {
			phys.push_back(new PhyStub("cache.multi.phy." + std::to_string(i)));
			managers.push_back(new ManagerUnderTest("cache.multi." + std::to_string(i),
				makeHost("cache.multi.host." + std::to_string(i)), phys.back(),
				(i % 2 == 0) ? kWriteCache : kTurnedOff, 1, 1));
			managers.back()->SetupTriggers();
		}
		for (unsigned int i = 0; i < managers.size(); i++) {
			const Caching_Mode expected = (i % 2 == 0) ? Caching_Mode::WRITE_CACHE : Caching_Mode::TURNED_OFF;
			check(managers[i]->ModeOf(0) == expected,
			      "manager " + std::to_string(i) + " of six holds its own mode");
		}
		// Every WRITE_CACHE manager among them still behaves like one.
		for (unsigned int i = 0; i < managers.size(); i += 2) {
			checkWriteCacheCycle(*managers[i], *phys[i],
			                     "manager " + std::to_string(i) + " of six");
		}
		for (auto* m : managers) delete m;
		for (auto* p : phys) delete p;
	}

	std::cout << "  page_bytes=" << kPageBytes << std::endl;

	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
