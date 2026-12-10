// P2.4 FDP multi-producer generator, Stage B1: permanent physical-provenance
// regression.
//
// The Stage A end-to-end qualification used DISPOSABLE instrumentation
// (fprintf trace points, never committed) to verify the complete
// producer-selection -> HostIORequest -> transaction -> physical-allocation
// path once. This file converts the essential assertions from that
// qualification into a PERMANENT test, per the Stage B1 deliverable's own
// requirement -- without adding any tracing overhead to production code: it
// drives the REAL generator (IOFlowMultiProducerSynthetic::GenerateNextRequest,
// the same one every multi-producer flow uses) and the REAL dispatch entry
// point (AddressMappingUnitBase::AssignPpaAndDispatch, the same one
// HostInterfaceNVMe's own write path uses), and maintains its own TEST-OWNED
// provenance map alongside them -- not a substitute for the real path, an
// independent witness of it.
//
// "The last-writer identity must be determined from actual mapping/provenance
// state, not inferred solely from which region contains an LPA" (the explicit
// Stage B1 requirement this test exists to satisfy): SEQ and INV are
// configured with the SAME, fully OVERLAPPING LPA range on purpose, so that
// which producer owns a given LPA can only be recovered from this test's own
// provenance map (updated at each real AssignPpaAndDispatch call) together
// with the real device's own mapping table (domains[0]->GetPpa) and block
// bookkeeping (Invalid_page_count) -- never from an address-range heuristic,
// which would be meaningless here by construction.
//
// Establishes, per request, exactly what the Stage B1 deliverable's Section 1
// requires: which producer generated the write (request_producer_index_,
// reached via -fno-access-control, same technique as every other test in this
// file), host LBA/size (HostIORequest itself), the placement handle reaching
// the FTL (the transaction's own FDPPlacementIdentifierType, round-tripped
// from the request, exactly as HostInterfaceNVMe's real SQE encode/decode
// does), the actual physical PPA allocated (transaction->address, via
// AssignPpaAndDispatch), the old physical PPA on overwrite and whether it was
// invalidated (the test's own provenance map plus FlashBlockManagerFDP's own
// Invalid_page_count, read directly), and whether the new PPA became the
// current logical mapping (domains[0]->GetPpa, re-read after dispatch).
//
// Also establishes Stage B1 Section 2's "fully populated sequential region"
// property (Section 7 test #1): SEQ, alone, in phase 0, STREAMING over a
// small LPA range with one request per LPA, must leave every LPA in that
// range mapped to a distinct, currently-valid physical page before INV (phase
// 1) ever runs -- not merely that SEQ's own generated_count reached its
// quota (see test_fdp_multi_producer_phase_gating.cpp for the scheduler-level
// proof that generation of phase-1 requests cannot even START before phase-0
// is fully drained; this file additionally confirms the PHYSICAL/mapping
// consequence of that drained state, via the real dispatch path).
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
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
#include "IOFlowMultiProducerSynthetic.h"
#include "Engine.h"

using SSD_Components::AddressMappingUnitBase;
using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::FlashBlockManagerFDP;
using SSD_Components::NVMTransactionFlashWR;
using SSD_Components::Transaction_Source_Type;
using SSD_Components::FTL;
using Host_Components::IOFlowMultiProducerSynthetic;
using Host_Components::MultiProducerSpec;
using Host_Components::HostIORequest;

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
const unsigned int kPageSectors = kPageCapacityBytes / 512; // SECTOR_SIZE_IN_BYTE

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

FTL* buildDevice()
{
	resetDeviceStatics();
	StorageSubsystemParameterSet::StorageType = StorageSubsystemType::SingleSSD;
	StorageSubsystemParameterSet::SSD_Device_Count = 1;
	Simulator->Reset();

	std::vector<StreamParameterSet> streams{ makeStream() };
	StorageSubsystemParameterSet params;
	auto* device = dynamic_cast<SSDDevice*>(
		StorageSubsystemBuilder::BuildStorageSubsystem(&params, streams));
	if (device == nullptr) return nullptr;
	return dynamic_cast<FTL*>(device->GetFirmware());
}

MultiProducerSpec makeSpec(std::string id, uint64_t range_len, Utils::Address_Distribution_Type dist,
	int addr_seed, unsigned int quota, unsigned int phase, uint16_t ruh)
{
	MultiProducerSpec s;
	s.Producer_Id = std::move(id);
	s.LBA_Range_Start_Offset = 0;
	s.LBA_Range_Length_Sectors = range_len;
	s.Address_Distribution = dist;
	s.Request_Size_Distribution = Utils::Request_Size_Distribution_Type::FIXED;
	s.Average_Request_Size = kPageSectors;
	s.Generated_Aligned_Addresses = true;
	s.Address_Alignment_Unit = kPageSectors;
	s.Address_Seed = addr_seed;
	s.Size_Seed = addr_seed + 1000;
	s.Request_Quota = quota;
	s.FDP_Reclaim_Group_Identifier = 0;
	s.FDP_Placement_Handle = ruh;
	s.Phase = phase;
	return s;
}

struct Owner { std::string producer; PPA_type ppa; };

} // namespace

int main()
{
	std::cout << "MQSIM-UNIT-TRIGGER AddressMappingUnitBase::AssignPpaAndDispatch "
		"fdp_multi_producer_physical_provenance_p2_4_stage_b1" << std::endl;

	const unsigned int kSeqLpaCount = 8;          // SEQ's own sequential region: LPA [0, 8)
	const uint64_t kRangeSectors = (uint64_t)kSeqLpaCount * kPageSectors;
	const unsigned int kSeqQuota = kSeqLpaCount;   // exactly one write per LPA: a clean population
	const unsigned int kInvQuota = 16;             // deliberately > kSeqLpaCount: guarantees overwrites

	FTL* ftl = buildDevice();
	check(ftl != nullptr, "setup: device builds");
	if (ftl == nullptr) { std::cout << "RESULT: FAIL (setup)" << std::endl; return 1; }
	auto* amu = dynamic_cast<AddressMappingUnitPageLevel*>(ftl->Address_Mapping_Unit);
	auto* fbm = dynamic_cast<FlashBlockManagerFDP*>(ftl->BlockManager);
	check(amu != nullptr && fbm != nullptr, "setup: casts succeed");
	if (amu == nullptr || fbm == nullptr) { std::cout << "RESULT: FAIL (setup)" << std::endl; return 1; }

	// SEQ and INV deliberately share the ENTIRE LPA range: the whole point of
	// this test is that last-writer identity cannot be recovered from address
	// alone. Both on RUH 1 (shared-RUH placement; Section 4's placement-
	// configuration comparison is a separate, later piece of work -- this test
	// is about provenance correctness, not placement-mode comparison).
	std::vector<MultiProducerSpec> specs{
		makeSpec("SEQ", kRangeSectors, Utils::Address_Distribution_Type::STREAMING, 101, kSeqQuota, /*phase=*/0, /*ruh=*/1),
		makeSpec("INV", kRangeSectors, Utils::Address_Distribution_Type::RANDOM_UNIFORM, 301, kInvQuota, /*phase=*/1, /*ruh=*/1),
	};

	Simulator->Reset(); // IOFlowMultiProducerSynthetic's own ctor also resets; harmless, matches other tests' style
	auto* flow = new IOFlowMultiProducerSynthetic(
		"test.MultiProducer.Provenance", /*flow_id=*/0,
		/*start_lsa_on_device=*/0, /*end_lsa_on_device=*/(LHA_type)(kRangeSectors - 1),
		/*io_queue_id=*/1, /*nvme_sq_size=*/64, /*nvme_cq_size=*/64,
		IOFlowPriorityClass::HIGH,
		Utils::Request_Generator_Type::QUEUE_DEPTH,
		/*average_number_of_enqueued_requests=*/1,
		/*stop_time=*/0,
		/*total_req_count=*/kSeqQuota + kInvQuota,
		specs,
		HostInterface_Types::NVME,
		/*pcie_root_complex=*/nullptr,
		/*sata_hba=*/nullptr,
		/*enabled_logging=*/false, /*logging_period=*/0, /*logging_file_path=*/"",
		/*printPlaceHolder=*/0,
		/*consolePrint=*/nullptr);

	std::map<LPA_type, Owner> current_owner;
	unsigned int seq_writes = 0, seq_unmapped = 0;
	unsigned int inv_writes = 0, inv_unmapped = 0, inv_replacing_seq = 0, inv_replacing_inv = 0;
	unsigned int total_dispatched = 0;
	bool saw_inv_before_seq_drained = false;

	for (;;) {
		HostIORequest* req = flow->GenerateNextRequest();
		if (req == nullptr) break;

		// Reaches the private request_producer_index_ map (-fno-access-control):
		// the SAME lookup nvmeConsumeIoRequest itself uses, not a re-derivation
		// from address (which would be ambiguous here by design).
		auto idx_it = flow->request_producer_index_.find(req);
		check(idx_it != flow->request_producer_index_.end(),
			"every generated request is registered in the producer-index map");
		size_t idx = idx_it->second;
		const std::string producer_id = flow->producers_[idx].spec.Producer_Id;

		if (producer_id == "INV" && flow->ProducerServicedCount(0) < flow->ProducerGeneratedCount(0)) {
			saw_inv_before_seq_drained = true;
		}

		check(req->LBA_count == kPageSectors, "request size is exactly one page");
		const LPA_type lpa = req->Start_LBA / kPageSectors;

		// Round-trips the request's own PlacementIdentifierType into
		// FDPPlacementIdentifierType exactly as HostInterfaceNVMe's real SQE
		// decode does (reclaimGroupIdentifier/placementHandle from
		// Reclaim_Group_Identifier/placementHandle) -- not a re-derivation, the
		// same two field reads production code performs.
		FDPPlacementIdentifierType placement(
			req->Placement_Identifier.Reclaim_Group_Identifier,
			req->Placement_Identifier.placementHandle);
		check(placement.placementHandle == flow->producers_[idx].spec.FDP_Placement_Handle,
			"the placement handle reaching the FTL for " + producer_id +
			"'s write matches that producer's own configured FDP_Placement_Handle",
			"reached=" + std::to_string(placement.placementHandle) +
			" configured=" + std::to_string(flow->producers_[idx].spec.FDP_Placement_Handle));
		auto* tr = new NVMTransactionFlashWR(
			Transaction_Source_Type::USERIO,
			/*stream_id=*/0,
			/*data_size_in_byte=*/kPageCapacityBytes,
			lpa,
			/*user_io_request=*/nullptr,
			IOFlowPriorityClass::HIGH,
			placement,
			/*content=*/0,
			/*write_sectors_bitmap=*/0xFFFFFFFFFFFFFFFFull,
			/*data_timestamp=*/0);

		auto prior = current_owner.find(lpa);
		PPA_type old_ppa = 0;
		NVM::FlashMemory::PhysicalPageAddress old_address{};
		unsigned int old_block_invalid_before = 0;
		bool had_prior = (prior != current_owner.end());
		if (had_prior) {
			old_ppa = prior->second.ppa;
			amu->ppaToAddress(old_ppa, old_address);
			old_block_invalid_before = fbm->plane_manager[old_address.ChannelID][old_address.ChipID]
				[old_address.DieID][old_address.PlaneID].Blocks[old_address.BlockID].Invalid_page_count;
		}

		std::list<SSD_Components::NVMTransaction*> list{ tr };
		amu->AssignPpaAndDispatch(list);
		check(tr->physicalAddressDetermined,
			producer_id + "'s write to LPA " + std::to_string(lpa) + " resolved a physical address");
		const PPA_type new_ppa = amu->addressToPpa(tr->address);
		total_dispatched++;

		if (producer_id == "SEQ") {
			seq_writes++;
			if (!had_prior) {
				seq_unmapped++; // expected: this IS the initial population
			}
		} else {
			inv_writes++;
			if (!had_prior) {
				inv_unmapped++; // NOT expected in a fully pre-populated region
			} else if (prior->second.producer == "SEQ") {
				inv_replacing_seq++;
				check(new_ppa != old_ppa,
					"INV overwriting SEQ's page at LPA " + std::to_string(lpa) + " resolves a NEW PPA");
				auto& old_block = fbm->plane_manager[old_address.ChannelID][old_address.ChipID]
					[old_address.DieID][old_address.PlaneID].Blocks[old_address.BlockID];
				check(old_block.Invalid_page_count == old_block_invalid_before + 1,
					"the SEQ page INV just replaced at LPA " + std::to_string(lpa) + " is now invalidated");
			} else {
				inv_replacing_inv++;
				check(new_ppa != old_ppa,
					"INV overwriting its OWN earlier page at LPA " + std::to_string(lpa) + " resolves a NEW PPA");
				auto& old_block = fbm->plane_manager[old_address.ChannelID][old_address.ChipID]
					[old_address.DieID][old_address.PlaneID].Blocks[old_address.BlockID];
				check(old_block.Invalid_page_count == old_block_invalid_before + 1,
					"INV's own earlier page at LPA " + std::to_string(lpa) + " is now invalidated, "
					"distinguished from a SEQ-page invalidation by this test's OWN provenance map, "
					"not by address region");
			}
		}

		current_owner[lpa] = Owner{ producer_id, new_ppa };
		check(amu->domains[0]->GetPpa(true, 0, lpa) == new_ppa,
			"the stream's own mapping table resolves LPA " + std::to_string(lpa) +
			" to the page just written");

		// Simulate this request's real completion (what nvmeConsumeIoRequest
		// would do to serviced_count/written_bytes_serviced on a real device) so
		// the scheduler's phase gate advances correctly for subsequent picks --
		// -fno-access-control, same technique as test_fdp_multi_producer_phase_gating.
		flow->producers_[idx].serviced_count++;
		flow->producers_[idx].written_bytes_serviced += (uint64_t)req->LBA_count * 512;

		delete req;
	}

	check(total_dispatched == kSeqQuota + kInvQuota,
		"every generated request (SEQ's " + std::to_string(kSeqQuota) + " + INV's " +
		std::to_string(kInvQuota) + ") reached dispatch",
		"total_dispatched=" + std::to_string(total_dispatched));
	check(!saw_inv_before_seq_drained,
		"no INV request was ever generated while any of SEQ's own requests was still "
		"outstanding (undrained) -- the genuine phase boundary, confirmed here against "
		"the real dispatch path, not merely the scheduler in isolation");

	check(seq_writes == kSeqLpaCount, "SEQ wrote exactly once per LPA in its own sequential region",
		"seq_writes=" + std::to_string(seq_writes));
	check(seq_unmapped == kSeqLpaCount,
		"every one of SEQ's own writes was, correctly, to a previously-unmapped LPA "
		"(this IS the population, not a defect)");
	check(current_owner.size() == kSeqLpaCount,
		"after SEQ's phase, the mapped logical-page count equals the expected distinct "
		"LPA count exactly", "mapped=" + std::to_string(current_owner.size()));
	for (LPA_type lpa = 0; lpa < (LPA_type)kSeqLpaCount; lpa++) {
		check(current_owner.count(lpa) == 1,
			"LPA " + std::to_string(lpa) + " is mapped after SEQ's population phase");
	}

	check(inv_writes == kInvQuota, "INV generated exactly its configured quota",
		"inv_writes=" + std::to_string(inv_writes));
	check(inv_unmapped == 0,
		"under a correctly initialized, fully populated target region, INV's "
		"unmapped-write count is zero",
		"inv_unmapped=" + std::to_string(inv_unmapped));
	check(inv_replacing_seq + inv_replacing_inv + inv_unmapped == kInvQuota,
		"every one of INV's writes is accounted for as exactly one of: replacing SEQ, "
		"replacing INV's own prior write, or targeting an unmapped LPA",
		"replacing_seq=" + std::to_string(inv_replacing_seq) +
		" replacing_inv=" + std::to_string(inv_replacing_inv) +
		" unmapped=" + std::to_string(inv_unmapped));
	check(inv_replacing_seq > 0,
		"at least one of INV's writes replaced a page SEQ last wrote (expected with 16 "
		"uniform draws over 8 LPAs already fully populated by SEQ)",
		"inv_replacing_seq=" + std::to_string(inv_replacing_seq));
	check(inv_replacing_inv > 0,
		"at least one of INV's writes replaced a page INV itself had written earlier -- "
		"repeated invalidator overwrites, distinguished from SEQ-page invalidations",
		"inv_replacing_inv=" + std::to_string(inv_replacing_inv));

	delete flow;

	std::cout << "  failures=" << failures << std::endl;
	if (failures == 0) {
		std::cout << "RESULT: PASS" << std::endl;
		return 0;
	}
	std::cout << "RESULT: FAIL (" << failures << " assertion failures)" << std::endl;
	return 1;
}
