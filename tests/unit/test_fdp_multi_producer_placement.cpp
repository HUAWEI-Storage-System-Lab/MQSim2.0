// P2.4 FDP multi-producer generator, Stage A: physical-placement and
// overlapping-LPA-invalidation proof.
//
// The Stage A deliverable explicitly warns against inferring shared physical
// occupancy merely from two writes resolving to the same managementId value
// (FlashBlockManagerFDP::managementId(stream_id, rgi, ruh)): that index alone
// does not prove two producers' pages landed in the same physical block,
// only that they asked the same frontier slot for one.
//
// This file drives REAL NVMTransactionFlashWR objects through the exact same
// entry point HostInterfaceNVMe's own host-to-flash path uses --
// AddressMappingUnitBase::AssignPpaAndDispatch, a public, shared (ZNS and
// page-level FTLs both implement it) dispatch point -- and then inspects
// FlashBlockManagerFDP's own PRIVATE plane_manager/Data_wf state directly
// (-fno-access-control, the same technique test_zns_global_address_
// correctness.cpp already established) to confirm, independently of the
// transaction's own self-reported address:
//   1. two producers (here modeled as two Stream-local LPAs under the SAME
//      stream_id, since IOFlowMultiProducerSynthetic's whole design point is
//      that multiple producers share ONE MQSim stream) assigned the SAME RUH
//      resolve to the SAME physical BlockID, and that block's own
//      Current_page_write_index genuinely advances across both writes (not
//      merely that the transactions' own self-reported addresses happen to
//      agree) -- real, physical co-location.
//   2. two producers assigned DIFFERENT RUHs resolve to DISTINCT physical
//      BlockIDs, each independently tracked.
//   3. a second write to an already-written LPA (the overlapping-address
//      foundation two producers sharing an LPA range need) correctly
//      invalidates the old physical page, resolves a new PPA, and leaves the
//      stream's own mapping-table entry pointing at the new page -- with no
//      second mapping domain created for it.
//
// This file does not touch IOFlowMultiProducerSynthetic at all: it tests the
// EXISTING, UNMODIFIED FlashBlockManagerFDP/AddressMappingUnitPageLevel write
// path directly, which is the whole point -- Stage A's generator introduces
// no new block-manager, mapping-domain or GC behavior, so proving the
// existing path already does what the paper's mechanism needs is exactly
// what this test is for.
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "AddressMappingUnitBase.h"
#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerFDP.h"
#include "NVMTransactionFlashWR.h"
#include "DeviceParameterSet.h"
#include "StorageSubsystemBuilder.h"
#include "StorageSubsystemParameterSet.h"
#include "StreamParameterSet.h"
#include "SSDDevice.h"
#include "FTL.h"
#include "Engine.h"

using SSD_Components::AddressMappingUnitBase;
using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::FTL;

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

const unsigned int kChannels = 1, kChips = 1, kDies = 1, kPlanes = 1;
const unsigned int kBlocksPerPlane = 128;
const unsigned int kPagesPerBlock = 8;
const unsigned int kPageCapacityBytes = 16384;

void resetDeviceStatics()
{
	DeviceParameterSet::Seed = 1;
	DeviceParameterSet::Enabled_Preconditioning = false;
	DeviceParameterSet::Block_Management_Mode = SSD_Components::BlockAllocationSchemeType::MultiStream;
	DeviceParameterSet::NVMeFDPEnabled = true;
	DeviceParameterSet::NVMeFDPMode = SSD_Components::RUHIsolationModes::PERSISTENTLY_ISOLATED;
	DeviceParameterSet::Flash_Channel_Count = kChannels;
	DeviceParameterSet::Chip_No_Per_Channel = kChips;
	DeviceParameterSet::Flash_Parameters.Die_No_Per_Chip = kDies;
	DeviceParameterSet::Flash_Parameters.Plane_No_Per_Die = kPlanes;
	DeviceParameterSet::Flash_Parameters.Block_No_Per_Plane = kBlocksPerPlane;
	DeviceParameterSet::Flash_Parameters.Page_No_Per_Block = kPagesPerBlock;
	DeviceParameterSet::Flash_Parameters.Page_Capacity = kPageCapacityBytes;
	DeviceParameterSet::Overprovisioning_Ratio = 0.0;
	DeviceParameterSet::Ideal_Mapping_Table = true;
	DeviceParameterSet::CMT_Capacity = 2097152;
	DeviceParameterSet::Plane_Allocation_Scheme = SSD_Components::Flash_Plane_Allocation_Scheme_Type::CWDP;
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

FTL* buildDevice(unsigned int stream_count)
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

NVMTransactionFlashWR* makeWrite(stream_id_type stream_id, LPA_type lpa, uint16_t rgi, uint16_t ruh)
{
	return new NVMTransactionFlashWR(
		Transaction_Source_Type::USERIO,
		stream_id,
		/*data_size_in_byte=*/kPageCapacityBytes,
		lpa,
		/*user_io_request=*/nullptr,
		IOFlowPriorityClass::HIGH,
		FDPPlacementIdentifierType(rgi, ruh),
		/*content=*/0,
		/*write_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull,
		/*data_timestamp=*/0);
}

} // namespace

int main()
{
	std::cout << "MQSIM-UNIT-TRIGGER FlashBlockManagerFDP::managementId "
		"fdp_multi_producer_physical_placement_p2_4_stage_a" << std::endl;

	// ---- Scenario 1: two producers, SAME RUH -> genuine physical co-location ----
	{
		FTL* ftl = buildDevice(1);
		check(ftl != nullptr, "S1 setup: device builds");
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitPageLevel*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerFDP*>(ftl->BlockManager);
			check(amu != nullptr && fbm != nullptr, "S1 setup: casts succeed");
			if (amu != nullptr && fbm != nullptr) {
				// Two "producers" sharing one stream, same ruh=1, different LPAs
				// (matching IOFlowMultiProducerSynthetic's own design: multiple
				// producers inside one stream_id, each stamping its own placement
				// per request).
				auto* trA = makeWrite(/*stream_id=*/0, /*lpa=*/0, /*rgi=*/0, /*ruh=*/1);
				std::list<SSD_Components::NVMTransaction*> listA{ trA };
				amu->AssignPpaAndDispatch(listA);

				auto* trB = makeWrite(/*stream_id=*/0, /*lpa=*/1, /*rgi=*/0, /*ruh=*/1);
				std::list<SSD_Components::NVMTransaction*> listB{ trB };
				amu->AssignPpaAndDispatch(listB);

				check(trA->physicalAddressDetermined && trB->physicalAddressDetermined,
					"S1: both writes resolved a physical address synchronously");
				check(trA->address.BlockID == trB->address.BlockID,
					"S1: two producers sharing RUH=1 resolve to the SAME physical BlockID",
					"blockA=" + std::to_string(trA->address.BlockID) +
					" blockB=" + std::to_string(trB->address.BlockID));

				// Independent confirmation, not trusting the transactions' own
				// self-reported address: the block's own bookkeeping, reached
				// directly, shows BOTH pages landed in it.
				auto& plane = fbm->plane_manager[trA->address.ChannelID][trA->address.ChipID]
					[trA->address.DieID][trA->address.PlaneID];
				check(plane.Blocks[trA->address.BlockID].Current_page_write_index == 2,
					"S1: the shared block's own write index independently shows 2 pages written, "
					"not merely that two transactions report the same BlockID",
					"write_index=" + std::to_string(plane.Blocks[trA->address.BlockID].Current_page_write_index));
				check(trA->address.PageID != trB->address.PageID,
					"S1: the two co-located pages are at distinct PageIDs within that one block");
			}
		}
	}

	// ---- Scenario 2: two producers, DIFFERENT RUHs -> distinct frontiers/blocks ----
	{
		FTL* ftl = buildDevice(1);
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitPageLevel*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerFDP*>(ftl->BlockManager);
			if (amu != nullptr && fbm != nullptr) {
				auto* trA = makeWrite(0, /*lpa=*/0, 0, /*ruh=*/1);
				std::list<SSD_Components::NVMTransaction*> listA{ trA };
				amu->AssignPpaAndDispatch(listA);

				auto* trB = makeWrite(0, /*lpa=*/1, 0, /*ruh=*/2);
				std::list<SSD_Components::NVMTransaction*> listB{ trB };
				amu->AssignPpaAndDispatch(listB);

				check(trA->address.BlockID != trB->address.BlockID,
					"S2: two producers on DIFFERENT RUHs (1 vs 2) resolve to DISTINCT physical "
					"BlockIDs",
					"blockA=" + std::to_string(trA->address.BlockID) +
					" blockB=" + std::to_string(trB->address.BlockID));

				auto& plane = fbm->plane_manager[trA->address.ChannelID][trA->address.ChipID]
					[trA->address.DieID][trA->address.PlaneID];
				check(plane.Blocks[trA->address.BlockID].Current_page_write_index == 1,
					"S2: RUH 1's own block independently shows exactly 1 page written");
				check(plane.Blocks[trB->address.BlockID].Current_page_write_index == 1,
					"S2: RUH 2's own block independently shows exactly 1 page written, "
					"confirming it is a separate block's own counter, not a re-read of RUH 1's");
			}
		}
	}

	// ---- Scenario 3: overlapping-LPA invalidation foundation ----
	{
		FTL* ftl = buildDevice(1);
		if (ftl != nullptr) {
			auto* amu = dynamic_cast<AddressMappingUnitPageLevel*>(ftl->Address_Mapping_Unit);
			auto* fbm = dynamic_cast<FlashBlockManagerFDP*>(ftl->BlockManager);
			if (amu != nullptr && fbm != nullptr) {
				const LPA_type shared_lpa = 5;

				// First producer's completed first write to this LPA.
				auto* tr1 = makeWrite(0, shared_lpa, 0, /*ruh=*/1);
				std::list<SSD_Components::NVMTransaction*> list1{ tr1 };
				amu->AssignPpaAndDispatch(list1);
				check(tr1->physicalAddressDetermined, "S3 setup: the first write resolves a physical address");
				const PPA_type old_ppa = amu->addressToPpa(tr1->address);
				const auto old_address = tr1->address;

				auto& plane_old = fbm->plane_manager[old_address.ChannelID][old_address.ChipID]
					[old_address.DieID][old_address.PlaneID];
				check(plane_old.Blocks[old_address.BlockID].Invalid_page_count == 0,
					"S3 setup: before any overwrite, the old page is not yet invalid");

				// A second producer -- or the same one -- overwriting the SAME LPA
				// (the overlapping-address foundation two producers sharing an LPA
				// range exercise).
				auto* tr2 = makeWrite(0, shared_lpa, 0, /*ruh=*/1);
				std::list<SSD_Components::NVMTransaction*> list2{ tr2 };
				amu->AssignPpaAndDispatch(list2);
				check(tr2->physicalAddressDetermined, "S3: the overwrite resolves a NEW physical address");

				const PPA_type new_ppa = amu->addressToPpa(tr2->address);
				check(new_ppa != old_ppa,
					"S3: the overwrite's resolved PPA differs from the original write's",
					"old_ppa=" + std::to_string(old_ppa) + " new_ppa=" + std::to_string(new_ppa));

				check(plane_old.Blocks[old_address.BlockID].Invalid_page_count == 1,
					"S3: the OLD physical page is now invalidated -- its own block's "
					"Invalid_page_count independently shows exactly 1",
					"invalid_count=" + std::to_string(plane_old.Blocks[old_address.BlockID].Invalid_page_count));

				// The stream's own mapping-table entry for this LPA now points at the
				// NEW page, and no second mapping domain was created for it: this is
				// the SAME domains[0]->GlobalMappingTable[shared_lpa] entry, re-read.
				check(amu->domains[0]->GetPpa(true, 0, shared_lpa) == new_ppa,
					"S3: the stream's own mapping table resolves this LPA to the NEW page -- "
					"producer identity is observational metadata, not part of the logical "
					"address identity: the SAME (stream_id, LPA) key is reused, not a new one");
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
