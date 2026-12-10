#include <memory>
// M2.4 Checkpoint 3 -- controlled, deterministic fixtures proving the pSLC
// pool-reservation (Stage A) and foreground host-write routing (Stage B/C/D)
// mechanisms, driven through the REAL, unmodified
// AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite entry point --
// no host workload, no main.cpp, no runtime gate involved anywhere in this
// file (the gate lives in main.cpp and is never reached by a unit test).
//
// WHAT THIS FILE PINS, mapped onto Stage F's 18-item list:
//   1  Correct reserved block counts               -- A
//   2  Physical block partitioning                 -- A
//   3  Per-die and per-plane distribution           -- A (two planes)
//   6  Native write bypass after exhaustion         -- C
//   8  pSLC page-capacity enforcement               -- B
//   9  No cross-pool allocation                     -- A/D
//   10 No double allocation                         -- A
//   11 Mapping and validity consistency             -- B
//   12 Native-space reservation                     -- A
//   15 Native GC threshold scoping                  -- D
//   17 Disabled-pSLC preservation                   -- E
//   18 Deterministic repeated runs                  -- (throughout)
//
// Items 4/5/14 (pSLC-only initial writes / correct pSLC program latency /
// correct host completion) are pinned together with genuine, unstubbed NAND
// scheduling in test_pslc_live_dispatch.cpp. Item 7 (native one-shot
// preservation) and item 16 (unsupported combinations rejected) are pinned in
// test_pslc_physical_operations.cpp and tests/storage/test_pslc_config_
// validation.py respectively -- not duplicated here. Item 13 (full-pool
// backpressure) is inherited, unperturbed, from the existing N-61/overfull
// regression coverage: this checkpoint's own routing change does nothing but
// fall through to the UNCHANGED native allocator once PslcAdmissionOpen()
// is false, so no new backpressure mechanism exists to pin here.
#include <iostream>
#include <string>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "GCAndWLUnitBase.h"
#include "FTL.h"
#include "TSUBase.h"
#include "NVMTransactionFlashWR.h"
#include "Stats.h"
#include "PslcCapacityModel.h"
#include "../utils/LogicalAddressPartitioningUnit.h"
#include "../sim/Engine.h"

using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::FTL;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::FlashBlockManagerMultiStream;
using SSD_Components::GCAndWLUnitBase;
using SSD_Components::GC_Block_Selection_Policy_Type;
using SSD_Components::NVMTransactionFlash;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::PlaneBookKeepingType;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::TSUBase;
using Utils::LogicalAddressPartition;
using NVM::FlashMemory::FlashChip;
using NVM::FlashMemory::PhysicalPageAddress;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite "
	"pslc_admission_routes_to_the_reserved_pool_until_exhaustion_then_falls_back_to_native";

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

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 2;
const unsigned int kBlocks = 8, kPages = 24, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
const unsigned int kReservationPercent = 25;  // ceil(8 * 25 / 100) = 2 reserved blocks/plane

std::vector<std::vector<flash_channel_ID_type>> assignAll(unsigned int count)
{
	std::vector<std::vector<flash_channel_ID_type>> out;
	std::vector<flash_channel_ID_type> one;
	for (unsigned int i = 0; i < count; i++) { one.push_back((flash_channel_ID_type)i); }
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

std::vector<std::unique_ptr<DeviceStats>> stats_pool;
DeviceStats& newDeviceStats()
{
	stats_pool.push_back(std::unique_ptr<DeviceStats>(new DeviceStats()));
	return *stats_pool.back();
}

class GcStub : public GCAndWLUnitBase
{
public:
	explicit GcStub(DeviceStats& stats)
		: GCAndWLUnitBase("pslc.pool.gc", nullptr, nullptr, nullptr, nullptr,
		                  GC_Block_Selection_Policy_Type::GREEDY,
		                  0.05, false, 0.005,
		                  kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
		                  kSectorsPerPage, false, 0.0, /*max_ongoing_gc_reqs_per_plane*/ 1,
		                  false, false, 100, 1, stats) {}
	bool GCIsInUrgentMode(const FlashChip*) override { return false; }
	void CheckGcRequired(const unsigned int, const PhysicalPageAddress&) override { ++CheckGcRequiredCalls; }
	int CheckGcRequiredCalls = 0;
	// M2.5 Checkpoint 4.  block_manager/address_mapping_unit are GCAndWLUnitBase's
	// own PROTECTED members, nullptr at construction here only because bm/amu
	// do not exist yet when gc must be constructed (bm's own constructor takes
	// &gc). CheckFoldbackRequired (Checkpoint 4) now genuinely dereferences
	// both, unlike Checkpoint 2/3's GC methods, which never did -- so the real
	// objects must be wired in after all four are constructed, exactly
	// mirroring how FlashBlockManagerBase::SetGCAndWLUnit already does the
	// same thing in the opposite direction.
	void WireLate(SSD_Components::FlashBlockManagerBase* bm, SSD_Components::AddressMappingUnitBase* amu)
	{
		block_manager = bm;
		address_mapping_unit = amu;
	}
};

class StubTsu : public TSUBase
{
public:
	explicit StubTsu(FTL* ftl)
		: TSUBase("pslc.pool.tsu", ftl, /*controller*/ nullptr,
			SSD_Components::Flash_Scheduling_Type::OUT_OF_ORDER,
			Flash_Technology_Type::QLC, kChannels, kChips, kDies, kPlanes,
			false, false, false, 0, 0, 0) {}
	void Schedule() override {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
	unsigned int GetTotalUserQueueDepthInSectors() const override { return 0; }
	bool HasOutstandingTransactions() const override { return false; }
protected:
	bool serviceReadTransaction(FlashChip*) override { return false; }
	bool serviceWriteTransaction(FlashChip*) override { return false; }
	bool serviceEraseTransaction(FlashChip*) override { return false; }
};

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(FTL* ftl, SSD_Components::FlashBlockManagerBase* bm, bool pslc_enabled, unsigned int pslc_pct)
		: AddressMappingUnitPageLevel("pslc.pool.amu", ftl, /*phy*/ nullptr, bm,
			// Ideal mapping (GlobalMappingTable, no CMT) deliberately: this test
			// exercises the pSLC ROUTING decision in isolation. GetPpa with
			// ideal_mapping=false requires a pre-existing CMT reservation
			// (installed by the host-interface cache-miss protocol this test
			// does not simulate) and asserts on a genuinely fresh LPA otherwise.
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, /*fdpEnabled*/ false, newDeviceStats(), partitionForDevice(),
			SSD_Components::CMT_Sharing_Mode::SHARED, /*fold_large_addresses*/ true,
			pslc_enabled, pslc_pct, Flash_Technology_Type::QLC) {}

	using AddressMappingUnitPageLevel::allocatePageInPlaneForUserWrite;
	using AddressMappingUnitPageLevel::domains;

	PPA_type mappedPpa(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
};

NVMTransactionFlashWR* makeWrite(LPA_type lpa, unsigned int plane)
{
	PhysicalPageAddress at(0, 0, 0, plane, 0, 0);
	NVMTransactionFlashWR* t = new NVMTransactionFlashWR(Transaction_Source_Type::USERIO, /*stream*/ 0,
		kSectorsPerPage * SECTOR_SIZE_IN_BYTE, lpa, /*ppa*/ 0, at,
		/*user_io_request*/ nullptr, FDPPlacementIdentifierType(0, 0), /*content*/ 0,
		/*related_read*/ nullptr, /*sectors*/ FULL_PROGRAMMED_PAGE, /*timestamp*/ 0);
	return t;
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	// =======================================================================
	// Section 1: pSLC-enabled construction -- Stage A partitioning.
	// =======================================================================
	{
		DeviceStats& stats = newDeviceStats();
		GcStub gc(stats);
		FlashBlockManagerMultiStream bm(&gc, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kBlocks, kPages, Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent);

		// ---- 1: correct reserved block count, matching the SAME formula
		// DeviceParameterSet validates with, independently re-derived here. ----
		const unsigned int expectedReserved = SSD_Components::PslcCapacity::ReservedBlocksPerPlane(kBlocks, kReservationPercent);
		check(expectedReserved == 2, "test fixture sanity: 25% of 8 blocks reserves exactly 2 (ceiling)",
			"expectedReserved=" + std::to_string(expectedReserved));
		check(bm.GetPslcReservedBlocksPerPlane() == expectedReserved,
			"1: the block manager's own reserved-block count matches the independently computed value",
			"got " + std::to_string(bm.GetPslcReservedBlocksPerPlane()));

		// ---- 2/3/9/12: physical partitioning, on EVERY plane independently,
		// never renumbering block IDs, with native/pSLC pools strictly disjoint. -
		for (unsigned int plane_id = 0; plane_id < kPlanes; plane_id++) {
			PhysicalPageAddress plane_addr(0, 0, 0, plane_id, 0, 0);
			PlaneBookKeepingType* plane_record = bm.GetPlaneBookkeepingEntry(plane_addr);

			for (unsigned int b = 0; b < kBlocks - expectedReserved; b++) {
				check(plane_record->Blocks[b].Mode == BlockDensityMode::NATIVE,
					"2/3: plane " + std::to_string(plane_id) + " block " + std::to_string(b) + " is NATIVE");
			}
			for (unsigned int b = kBlocks - expectedReserved; b < kBlocks; b++) {
				check(plane_record->Blocks[b].Mode == BlockDensityMode::PSLC,
					"2/3: plane " + std::to_string(plane_id) + " block " + std::to_string(b) + " is PSLC "
					"(physical block IDs unchanged -- the high end of the ID range, never renumbered)");
			}
			// 12: native-space reservation -- exactly blocksPerPlane - reserved
			// blocks are available to the native pool (one already taken as the
			// initial Data_wf/Translation_wf/GC_wf frontiers, matching the
			// pre-Checkpoint-3 construction exactly).
			check(plane_record->Free_block_pool.size() == (kBlocks - expectedReserved) - 3,
				"12: the native free pool holds exactly (native blocks) minus the 3 initial frontiers "
				"(Data_wf/Translation_wf/GC_wf) -- unaffected by pSLC reservation beyond the carve-out itself",
				"got " + std::to_string(plane_record->Free_block_pool.size()));
			// 9: no cross-pool contamination -- every block in the native pool
			// is itself NATIVE, every block in the pSLC pool is itself PSLC.
			bool native_pool_clean = true;
			for (const auto& entry : plane_record->Free_block_pool) {
				if (entry.second->Mode != BlockDensityMode::NATIVE) { native_pool_clean = false; }
			}
			check(native_pool_clean, "9: the native free pool contains only NATIVE-mode blocks");
			bool pslc_pool_clean = true;
			for (const auto& entry : plane_record->PSLC_Free_block_pool) {
				if (entry.second->Mode != BlockDensityMode::PSLC) { pslc_pool_clean = false; }
			}
			check(pslc_pool_clean, "9: the pSLC free pool contains only PSLC-mode blocks");
			// 10: no double allocation -- one of the 2 reserved blocks was
			// already drawn as the initial pSLC frontier (kStreams=1), so
			// exactly 1 remains in the free pool, not 2.
			check(plane_record->PSLC_Free_block_pool.size() == expectedReserved - 1,
				"10: exactly one reserved block remains free after the initial pSLC frontier draw -- "
				"the frontier block itself was removed from the pool, not left allocatable a second time",
				"got " + std::to_string(plane_record->PSLC_Free_block_pool.size()));
		}
	}

	// =======================================================================
	// Section 2: routing through the REAL AddressMappingUnitPageLevel entry
	// point -- Stage B (pSLC-only initial writes), Stage C (bypass after
	// exhaustion), Stage D (native GC threshold scoping), item 11 (mapping).
	// =======================================================================
	{
		DeviceStats& gcStats = newDeviceStats();
		GcStub gc(gcStats);
		FlashBlockManagerMultiStream bm(&gc, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kBlocks, kPages, Flash_Technology_Type::QLC, /*pslc_enabled*/ true, kReservationPercent);
		FTL ftl("pslc.pool.ftl", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, gcStats);
		StubTsu tsu(&ftl);
		AmuProbe amu(&ftl, &bm, /*pslc_enabled*/ true, kReservationPercent);
		ftl.BlockManager = &bm;
		ftl.TSU = &tsu;
		ftl.Address_Mapping_Unit = &amu;
		gc.WireLate(&bm, &amu);

		const unsigned int bits = SSD_Components::PslcCapacity::BitsPerCell(Flash_Technology_Type::QLC);
		const unsigned int effectiveCap = kPages / bits;  // 24/4 = 6 logical writes per pSLC block
		const unsigned int reserved = SSD_Components::PslcCapacity::ReservedBlocksPerPlane(kBlocks, kReservationPercent);
		// 1 block already drawn as the initial frontier, 1 remains free:
		// total pSLC capacity on this plane is 2 blocks * 6 effective pages = 12.
		const unsigned int totalPslcCapacity = reserved * effectiveCap;

		PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);

		// ---- 4/8/11: the first write is routed to pSLC, strided correctly,
		// and the mapping bookkeeping is fully consistent. --------------------
		NVMTransactionFlashWR* first = makeWrite(/*lpa*/ 100, /*plane*/ 0);
		first->address = plane0;
		amu.allocatePageInPlaneForUserWrite(first, false);
		check(first->Mode == BlockDensityMode::PSLC,
			"4: the first write (pSLC admission open) is routed through the pSLC allocator -- Mode=PSLC");
		check(first->address.PageID == 0,
			"4/8: the first logical write on a fresh pSLC block lands at physical page 0",
			"PageID=" + std::to_string(first->address.PageID));
		check(amu.mappedPpa(100) == first->PPA && first->PPA != NO_PPA,
			"11: the global mapping table reflects exactly the PPA this write was assigned -- "
			"mapping/validity bookkeeping is consistent regardless of which allocator ran",
			"mappedPpa=" + std::to_string(amu.mappedPpa(100)) + " first->PPA=" + std::to_string(first->PPA));

		// ---- 15: a pSLC write that does NOT roll over its frontier must not
		// touch the native GC threshold at all. ---------------------------------
		check(gc.CheckGcRequiredCalls == 0,
			"15: a pSLC write (no frontier rollover yet) never calls the native GC threshold check",
			"CheckGcRequiredCalls=" + std::to_string(gc.CheckGcRequiredCalls));

		// ---- 8: fill the pSLC pool to EXACT exhaustion (totalPslcCapacity
		// logical writes total, including the one already issued above), then
		// confirm admission closes and the NEXT write bypasses to native. ------
		unsigned int lpa_cursor = 101;
		for (unsigned int i = 1; i < totalPslcCapacity; i++) {
			NVMTransactionFlashWR* w = makeWrite(lpa_cursor++, /*plane*/ 0);
			w->address = plane0;
			check(bm.PslcAdmissionOpen(plane0, /*stream*/ 0),
				"8: admission is still open for write " + std::to_string(i) + " of " + std::to_string(totalPslcCapacity));
			amu.allocatePageInPlaneForUserWrite(w, false);
			check(w->Mode == BlockDensityMode::PSLC,
				"8: write " + std::to_string(i) + " is still routed to pSLC (pool not yet exhausted)");
		}
		check(!bm.PslcAdmissionOpen(plane0, /*stream*/ 0),
			"6: after exactly totalPslcCapacity (" + std::to_string(totalPslcCapacity) + ") logical writes, "
			"pSLC admission is permanently closed for this plane/stream");
		check(gc.CheckGcRequiredCalls == 0,
			"15: even after fully exhausting the pSLC pool via rollovers, the native GC threshold check "
			"was still never called -- pSLC rollover is never mistaken for a native-pool event",
			"CheckGcRequiredCalls=" + std::to_string(gc.CheckGcRequiredCalls));

		// ---- 6: the NEXT write, with admission closed, is routed to NATIVE,
		// unchanged, via the exact same (pre-Checkpoint-3) call path. ----------
		NVMTransactionFlashWR* overflow = makeWrite(lpa_cursor++, /*plane*/ 0);
		overflow->address = plane0;
		amu.allocatePageInPlaneForUserWrite(overflow, false);
		check(overflow->Mode == BlockDensityMode::NATIVE,
			"6: once pSLC admission is closed, the direct-bypass policy routes straight to native -- Mode=NATIVE");
		{
			PhysicalPageAddress native_plane_addr(0, 0, 0, 0, 0, 0);
			PlaneBookKeepingType* plane_record = bm.GetPlaneBookkeepingEntry(native_plane_addr);
			check(overflow->address.BlockID < kBlocks - reserved,
				"6/9: the overflow write's physical block is a NATIVE-range block ID, never one of the "
				"reserved pSLC blocks", "BlockID=" + std::to_string(overflow->address.BlockID));
			check(plane_record->Blocks[overflow->address.BlockID].Mode == BlockDensityMode::NATIVE,
				"6/9: ...and that block's own Mode confirms it");
		}
		check(amu.mappedPpa(overflow->LPA) == overflow->PPA,
			"11: the overflow (native) write's mapping is just as consistent as the pSLC-routed ones");
	}

	// =======================================================================
	// Section 3 (item 17): pSLC DISABLED reproduces the pre-Checkpoint-3
	// construction byte-for-byte -- no PSLC pool, no PSLC frontier, admission
	// always closed, every write native.
	// =======================================================================
	{
		DeviceStats& stats = newDeviceStats();
		GcStub gc(stats);
		FlashBlockManagerMultiStream bm(&gc, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
			kBlocks, kPages, Flash_Technology_Type::QLC);  // pslc_enabled defaults false

		check(!bm.PslcEnabled(), "17: PslcEnabled() is false when the trailing pSLC parameters are omitted");
		check(bm.GetPslcReservedBlocksPerPlane() == 0, "17: zero blocks are reserved when pSLC is disabled");
		PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);
		check(!bm.PslcAdmissionOpen(plane0, 0), "17: PslcAdmissionOpen is unconditionally false when pSLC is disabled");
		PlaneBookKeepingType* plane_record = bm.GetPlaneBookkeepingEntry(plane0);
		check(plane_record->PSLC_Data_wf == nullptr, "17: PSLC_Data_wf is never allocated when pSLC is disabled");
		check(plane_record->PSLC_Free_block_pool.empty(), "17: PSLC_Free_block_pool stays empty when pSLC is disabled");
		check(plane_record->Free_block_pool.size() == kBlocks - 3,
			"17: every block is available to the native pool (minus the 3 initial frontiers) -- "
			"byte-identical to construction before this checkpoint",
			"got " + std::to_string(plane_record->Free_block_pool.size()));
		for (unsigned int b = 0; b < kBlocks; b++) {
			check(plane_record->Blocks[b].Mode == BlockDensityMode::NATIVE,
				"17: block " + std::to_string(b) + " is NATIVE -- no block is ever marked PSLC when disabled");
		}
	}

	// =======================================================================
	// Section 4 (item 18): deterministic repeated runs -- constructing and
	// driving the identical sequence twice produces byte-identical resulting
	// state (addresses, pool sizes, Mode), with no hidden source of
	// nondeterminism (seeded RNG, wall-clock, pointer-value-derived ordering).
	// =======================================================================
	{
		auto run = [](unsigned int lpa_base) {
			DeviceStats& stats = newDeviceStats();
			GcStub gc(stats);
			FlashBlockManagerMultiStream bm(&gc, 1000, kStreams, kChannels, kChips, kDies, kPlanes,
				kBlocks, kPages, Flash_Technology_Type::QLC, true, kReservationPercent);
			FTL ftl("pslc.pool.ftl2", nullptr, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
				kSectorsPerPage, 1000, 2000, kOverprovisioning, 1000, 1, stats);
			StubTsu tsu(&ftl);
			AmuProbe amu(&ftl, &bm, true, kReservationPercent);
			ftl.BlockManager = &bm; ftl.TSU = &tsu; ftl.Address_Mapping_Unit = &amu;
			gc.WireLate(&bm, &amu);

			PhysicalPageAddress plane0(0, 0, 0, 0, 0, 0);
			NVMTransactionFlashWR* w = makeWrite(lpa_base, /*plane*/ 0);
			w->address = plane0;
			amu.allocatePageInPlaneForUserWrite(w, false);
			struct { BlockDensityMode mode; flash_block_ID_type block; flash_page_ID_type page; PPA_type ppa; } r
				= { w->Mode, w->address.BlockID, w->address.PageID, w->PPA };
			delete w;
			return r;
		};

		auto a = run(50);
		auto b = run(50);
		check(a.mode == b.mode && a.block == b.block && a.page == b.page && a.ppa == b.ppa,
			"18: two independently constructed rigs, driven through the identical sequence, "
			"produce byte-identical resulting state -- Mode, physical block, physical page, and PPA all agree");
	}

	std::cout << "RESULT: " << (failures == 0 ? "PASS" : "FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
