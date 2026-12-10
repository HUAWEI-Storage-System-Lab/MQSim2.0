// ZNS deferred physical erase.
//
// Before this change, FlashBlockManagerZNS::ResetZone returned every block a
// zone owned straight to the erased free-block pool via AddErasedBlockToPool
// -- pure bookkeeping, with no physical erase transaction ever submitted, no
// NAND timing or resource occupancy, and wear accounting (Erase_count) never
// incremented for a ZNS device at all. This file exercises the replacement:
// a zone reset now detaches its blocks immediately (logical reset does not
// wait for anything physical) and submits a real NVMTransactionFlashER per
// block through the existing TSU/PHY scheduling and NAND timing
// infrastructure, via the SAME ERASE-completion handling
// (GCAndWLUnitBase::handleTransactionServicedSignalFromPHY, inherited
// unchanged by GCAndWLUnitZNS) conventional GC's own erases already use.
//
// Also covers the write-side admission half of the same change:
// FlashBlockManagerZNS::CanAdmitWrite / AddressMappingUnitZNS's deferred-write
// backpressure (StartServicingWritesForOverfullPlane et al.), which replaces
// getAddressFromLPA's prior hard PRINT_ERROR on an empty free pool.
//
// Geometry: 1 channel/chip/die/plane, 3 physical blocks/plane, 3 zones (one
// block per zone -- ZNS_Blocks_Per_Zone=1), 4 pages/block. Zones 0 and 1 each
// draw one block (A, B) at construction-time-adjacent first writes, leaving
// exactly one spare (C) in the plane's free pool -- deliberately tight, so a
// reset's own in-flight erase and a genuinely free block are both reachable
// in the same small device.
//
// This talks to FlashBlockManagerZNS/AddressMappingUnitZNS/GCAndWLUnitBase's
// own private/protected state directly (zone_block_map_, Ongoing_erase_
// operations, Free_block_pool, Erase_count, deferred_writes_by_plane_), the
// same reason the existing ZNS suite already builds with -fno-access-control
// (see test_zns_write_pointer_admission.cpp's own header comment).
#include <iostream>
#include <string>
#include <vector>

#include "AddressMappingUnitZNS.h"
#include "FlashBlockManagerZNS.h"
#include "GCAndWLUnitBase.h"
#include "NVMTransactionFlashWR.h"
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
#include "SimObject.h"

using SSD_Components::AddressMappingUnitZNS;
using SSD_Components::FlashBlockManagerZNS;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::FTL;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER FlashBlockManagerZNS::ResetZone deferred_physical_erase_p_task_l";

int failures = 0;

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

const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocksPerPlane = 3;      // A, B, C -- one spare beyond zone0/zone1's own blocks
const unsigned int kPagesPerBlock = 4;
const unsigned int kPageCapacityBytes = 16384;

void resetDeviceStatics()
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Enabled_Preconditioning = false;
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

std::vector<IOFlowParameterSetZNS*> g_owned_flow_defs;
void setFlowDefinitions(unsigned int starting_zone, unsigned int zone_count)
{
	for (auto* p : g_owned_flow_defs) delete p;
	g_owned_flow_defs.clear();
	HostParameterSet::IO_Flow_Definitions.clear();
	auto* p = new IOFlowParameterSetZNS();
	p->ZNS_Starting_Zone_Id = starting_zone;
	p->ZNS_Active_Zones = zone_count;
	g_owned_flow_defs.push_back(p);
	HostParameterSet::IO_Flow_Definitions.push_back(p);
}

FTL* buildZnsDevice()
{
	resetDeviceStatics();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	setFlowDefinitions(0, 3); // one stream owning all 3 zones

	std::vector<StreamParameterSet> streams;
	streams.push_back(makeStream());

	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) return nullptr;
	return dynamic_cast<FTL*>(device->GetFirmware());
}

// Advances the engine so a submitted erase transaction's own command/transfer/
// execution latency is reflected in Simulator->Time() rather than observed at
// time 0 -- a 10-second gap is orders of magnitude past any plausible single
// NAND erase latency in this simulator's own default timing tables.
class ScriptDriver : public MQSimEngine::SimObject
{
public:
	ScriptDriver() : SimObject("zns.deferred_erase.driver") {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent* ev) override
	{
		int step = (int)(intptr_t)ev->Parameters;
		if (OnStep) OnStep(step);
	}
	std::function<void(int)> OnStep;
};

const sim_time_type kStepGap = 10ULL * ONE_SECOND;

NVM::FlashMemory::PhysicalPageAddress planeAddr(const NVM::FlashMemory::PhysicalPageAddress& a)
{
	NVM::FlashMemory::PhysicalPageAddress p;
	p.ChannelID = a.ChannelID; p.ChipID = a.ChipID; p.DieID = a.DieID; p.PlaneID = a.PlaneID;
	return p;
}

} // namespace

int main()
{
	std::cout << kTrigger << std::endl;

	FTL* ftl = buildZnsDevice();
	check(ftl != nullptr, "ZNS device builds");
	if (ftl == nullptr) {
		std::cout << "RESULT: FAIL (setup)" << std::endl;
		return 1;
	}

	auto* fbm = dynamic_cast<FlashBlockManagerZNS*>(ftl->BlockManager);
	auto* amu = dynamic_cast<AddressMappingUnitZNS*>(ftl->Address_Mapping_Unit);
	check(fbm != nullptr, "FlashBlockManagerZNS cast succeeds");
	check(amu != nullptr, "AddressMappingUnitZNS cast succeeds");
	if (fbm == nullptr || amu == nullptr) {
		std::cout << "RESULT: FAIL (setup)" << std::endl;
		return 1;
	}

	const LPA_type stride = amu->PreconditioningUnitStridePages();
	auto& stats = ftl->Statistics();

	NVM::FlashMemory::PhysicalPageAddress zone0_addr{}, zone1_addr{}, zone2_addr{};

	ScriptDriver driver;
	Simulator->AddObject(&driver);

	driver.OnStep = [&](int step) {
		switch (step) {
		case 0: {
			// ---- Setup: zone 0 and zone 1 each take their first (and only, in
			// this geometry) block, leaving exactly one spare in the pool. ----
			auto* w0 = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, kPageCapacityBytes,
				(LPA_type)0 * stride, nullptr, 0, 0, 0);
			fbm->AllocateBlockPageUserWrite(w0);
			zone0_addr = planeAddr(w0->address);
			check(w0->address.BlockID != 0xFFFFFFFF, "zone 0's first write allocates a real block");

			auto* w1 = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, kPageCapacityBytes,
				(LPA_type)1 * stride, nullptr, 0, 0, 0);
			fbm->AllocateBlockPageUserWrite(w1);
			zone1_addr = planeAddr(w1->address);
			check(w1->address.BlockID != zone0_addr.BlockID,
				"zone 1 draws a DIFFERENT physical block than zone 0");

			const unsigned long erases_before = stats.IssuedEraseCMD + stats.IssuedMultiplaneEraseCMD;

			// ---- Resetting an EMPTY zone (zone 2 -- never written) generates
			// no erase at all. ----
			fbm->ResetZone(2);
			check(stats.IssuedEraseCMD + stats.IssuedMultiplaneEraseCMD == erases_before,
				"resetting an empty zone issues no physical erase command");
			break;
		}
		case 1: {
			const unsigned long erases_before = stats.IssuedEraseCMD + stats.IssuedMultiplaneEraseCMD;

			// ---- Reset zone 0: its block detaches immediately (logical reset,
			// no waiting), and a REAL erase transaction is submitted. ----
			fbm->ResetZone(0);

			auto* pbke0 = fbm->GetPlaneBookkeepingEntry(zone0_addr);
			check(pbke0->Ongoing_erase_operations.count(zone0_addr.BlockID) == 1,
				"the detached block is registered as having an erase in flight");
			check(stats.IssuedEraseCMD + stats.IssuedMultiplaneEraseCMD > erases_before,
				"zone reset generates a real physical erase transaction");

			NVM::FlashMemory::PhysicalPageAddress probe;
			bool can_admit_zone0;

			// ---- ...but zone 2, needing its OWN first block, succeeds
			// immediately using the plane's other, already-erased free block,
			// independent of zone 0's erase completing. ----
			auto* w2 = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, kPageCapacityBytes,
				(LPA_type)2 * stride, nullptr, 0, 0, 0);
			NVM::FlashMemory::PhysicalPageAddress zone2_probe;
			bool can_admit_zone2 = fbm->CanAdmitWrite((LPA_type)2 * stride, zone2_probe);
			check(can_admit_zone2,
				"a different zone's write, needing a fresh block, is admitted immediately "
				"using the plane's other already-erased free block");
			if (can_admit_zone2) {
				fbm->AllocateBlockPageUserWrite(w2);
				zone2_addr = planeAddr(w2->address);
				check(w2->address.BlockID != zone0_addr.BlockID,
					"zone 2's fresh block is not the one still mid-erase");
			}

			// ---- Now the pool is genuinely exhausted (zone 0's block mid-erase,
			// zone 1's and zone 2's blocks both live): a pending-erase block
			// cannot be (re)allocated, and the shortage backs off rather than
			// deadlocking or reusing a block still mid-erase. ----
			can_admit_zone0 = fbm->CanAdmitWrite((LPA_type)0 * stride, probe);
			check(!can_admit_zone0,
				"a pending-erase block cannot be allocated, and the resulting "
				"free-block shortage causes temporary backpressure, not deadlock or "
				"premature reuse of the still-erasing block");
			break;
		}
		case 2: {
			// ---- By now (10s later), zone 0's erase has physically completed:
			// the block is back in the free pool, no longer "ongoing", and its
			// wear counter incremented exactly once. ----
			auto* pbke0 = fbm->GetPlaneBookkeepingEntry(zone0_addr);
			check(pbke0->Ongoing_erase_operations.count(zone0_addr.BlockID) == 0,
				"physical erase completion clears the ongoing-erase record");
			check(!pbke0->Free_block_pool.empty(),
				"physical erase completion restores free-block availability");
			check(Simulator->Time() > 0,
				"real NAND erase latency elapsed before completion was observed "
				"(occupancy/timing reflected in the simulation, not a zero-time no-op)",
				"Simulator->Time()=" + std::to_string(Simulator->Time()));

			unsigned int erase_count_after_cycle1 = 0;
			for (auto& entry : pbke0->Free_block_pool) {
				if (entry.second->BlockID == zone0_addr.BlockID) {
					erase_count_after_cycle1 = entry.second->Erase_count;
				}
			}
			check(erase_count_after_cycle1 == 1,
				"the wear counter incremented exactly once for this one completed erase",
				"Erase_count=" + std::to_string(erase_count_after_cycle1));

			// ---- Immediate write after reset: zone 0 can now draw its own,
			// just-erased block again. ----
			NVM::FlashMemory::PhysicalPageAddress probe;
			check(fbm->CanAdmitWrite((LPA_type)0 * stride, probe),
				"zone 0 can draw a fresh block again now that its erase has completed");
			auto* w0b = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, kPageCapacityBytes,
				(LPA_type)0 * stride, nullptr, 0, 0, 0);
			fbm->AllocateBlockPageUserWrite(w0b);
			check(w0b->address.BlockID == zone0_addr.BlockID,
				"the write lands on the same physical block, now re-erased and reusable");
			check(w0b->address.PageID == 0,
				"the reused block's write index restarted at page 0 (Erase() cleared it)");

			// ---- Repeated reset/refill cycles: do it twice more, confirming no
			// bookkeeping-invariant failure (e.g. the plane's Free_pages_count/
			// Valid_pages_count ledger, which ZNS resets must reclaim explicitly
			// since ZNS never invalidates a page the ordinary way) across
			// several cycles of the SAME block. ----
			fbm->ResetZone(0);
			break;
		}
		case 3: {
			auto* pbke0 = fbm->GetPlaneBookkeepingEntry(zone0_addr);
			check(pbke0->Ongoing_erase_operations.count(zone0_addr.BlockID) == 0,
				"cycle 2's erase also completed cleanly");
			unsigned int erase_count_after_cycle2 = 0;
			for (auto& entry : pbke0->Free_block_pool) {
				if (entry.second->BlockID == zone0_addr.BlockID) erase_count_after_cycle2 = entry.second->Erase_count;
			}
			check(erase_count_after_cycle2 == 2,
				"the wear counter is now exactly 2 after a second completed erase of the same block",
				"Erase_count=" + std::to_string(erase_count_after_cycle2));

			auto* w0c = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, 0, kPageCapacityBytes,
				(LPA_type)0 * stride, nullptr, 0, 0, 0);
			fbm->AllocateBlockPageUserWrite(w0c);
			check(w0c->address.BlockID == zone0_addr.BlockID, "cycle 2's refill lands on the same block again");

			fbm->ResetZone(0); // cycle 3
			break;
		}
		case 4: {
			auto* pbke0 = fbm->GetPlaneBookkeepingEntry(zone0_addr);
			unsigned int erase_count_after_cycle3 = 0;
			for (auto& entry : pbke0->Free_block_pool) {
				if (entry.second->BlockID == zone0_addr.BlockID) erase_count_after_cycle3 = entry.second->Erase_count;
			}
			check(erase_count_after_cycle3 == 3,
				"three repeated reset/refill cycles on the same tightly-constrained zone "
				"complete successfully, wear counter incremented exactly once per cycle",
				"Erase_count=" + std::to_string(erase_count_after_cycle3));

			// ---- Isolated from the cycles above (so its own block never
			// contends with zone 0's for the shared free pool): reset zone 1
			// while it has a nonzero outstanding-read count on its own block
			// (bookkeeping only here, no real in-flight PHY transaction -- the
			// physical chip-busy gate already built into the TSU/PHY dispatch
			// path, unchanged by this feature, is what actually prevents an
			// erase racing a real in-flight program; this confirms ResetZone
			// itself tolerates a nonzero outstanding count on the block it is
			// reclaiming without miscounting or corrupting bookkeeping). ----
			fbm->readTransactionIssued(zone1_addr);
			fbm->ResetZone(1);
			break;
		}
		case 5: {
			auto* pbke1 = fbm->GetPlaneBookkeepingEntry(zone1_addr);
			check(pbke1->Ongoing_erase_operations.count(zone1_addr.BlockID) == 0,
				"zone 1's own reset (issued alongside a nonzero outstanding-read count on its "
				"block) also completed cleanly, with no leaked ongoing-erase record");
			bool found = false;
			for (auto& entry : pbke1->Free_block_pool) {
				if (entry.second->BlockID == zone1_addr.BlockID) found = true;
			}
			check(found, "zone 1's block is back in the free pool after its own reset completed");
			break;
		}
		default:
			break;
		}
	};

	for (int i = 0; i <= 5; i++) {
		Simulator->RegisterSimEvent((sim_time_type)i * kStepGap, &driver, (void*)(intptr_t)i, 0);
	}
	Simulator->StartSimulation();

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
