// An unmapped read maps its LPA to the page allocated for it, and to no other
// LPA's page.
//
// N-54, the mapping half of the address handoff.  `test_nonexisting_read_page_
// ownership.cpp` pins the block manager publishing its allocation; this pins what
// `AddressMappingUnitPageLevel::onlineCreateEntryForReads` then does with it.
//
// The caller used to resolve the read's channel, chip, die and plane into a local
// copy and build the mapping from that copy, which carries the resolved topology
// but keeps the transaction's block and page -- both still zero.  Every LPA on this
// path was therefore mapped to block 0 / page 0 of its plane, while the frontier
// pages the manager had actually consumed were mapped by nobody.  Measured on the
// pre-fix tree: 403 simultaneously live LPAs on one physical page with no garbage
// collection running, 179 with it.  Because the page metadata is stamped with the
// transaction's address while the mapping named a different page, a user read
// could also resolve against another LPA's metadata and take that LPA's identity.
//
// THE INVARIANTS ARE OVER CURRENTLY LIVE STATE, not over totals.  "Every LPA ever
// created has its own PPA" is not a property a device has: rewrites and garbage
// collection legitimately let a physical page be reused once its previous owner is
// gone.  What must hold is that at any instant no two LIVE mappings name the same
// valid page.  Asserting the cumulative form instead reads a perfectly healthy
// device as broken, and is not asserted here.
//
// USER READS AND GC READS DIFFER, DELIBERATELY.  A user read must find its own LPA
// in the metadata of the page it is sent to.  A garbage-collection read is issued
// with NO_LPA on purpose and DISCOVERS its LPA from that metadata -- that is the
// mechanism by which GC learns which logical page it is relocating, not a fault.
// This test drives user reads only, so the metadata assertion below is the user
// contract; GC's NO_LPA discovery is exercised by the system suites.
//
// WHY ideal_mapping_table = true.  It is used ONLY to avoid the cached-mapping-table
// setup dependency: `CachedMappingTable::UpdateMappingInfo` asserts that an entry
// already exists, which production guarantees because this path is reached from
// `translateLpaToPpa` after a CMT lookup.  The address semantics under test are
// common to both modes -- `AddressMappingDomain::UpdateMappingInfo` writes
// `GlobalMappingTable` unconditionally and only ADDITIONALLY updates the CMT when
// not ideal -- so the mapping this test inspects is built by the same code either
// way.  Production, non-ideal behaviour is covered by the system regressions.
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "AddressMappingUnitPageLevel.h"
#include "FlashBlockManagerMultiStream.h"
#include "FlashBlockManagerFDP.h"
#include "NVMTransactionFlashRD.h"
#include "Stats.h"
#include "../nvm_chip/FlashMemory/PhysicalPageAddress.h"
#include "../utils/LogicalAddressPartitioningUnit.h"

using NVM::FlashMemory::PhysicalPageAddress;
using SSD_Components::AddressMappingUnitPageLevel;
using SSD_Components::DeviceStats;
using SSD_Components::Flash_Plane_Allocation_Scheme_Type;
using SSD_Components::NVMTransactionFlashRD;
using SSD_Components::Transaction_Source_Type;
using Utils::LogicalAddressPartition;

namespace {

const char* const kTrigger =
	"MQSIM-UNIT-TRIGGER AddressMappingUnitPageLevel::onlineCreateEntryForReads "
	"unmapped_read_maps_to_the_page_allocated_for_it";

const unsigned int kStreams = 1, kChannels = 1, kChips = 1, kDies = 1, kPlanes = 2;
const unsigned int kBlocks = 64, kPages = 64, kSectorsPerPage = 8;
const double kOverprovisioning = 0.1;
// Comfortably more LPAs than the two pages the broken path collapsed them onto,
// and well inside one frontier block per plane so no frontier rotation is needed
// -- rotation calls into a garbage-collection unit this focused harness has none of.
const unsigned int kReads = 60;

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

// Records what each physical page was stamped with, which is what a later read of
// that page would recover from its metadata.  The rest of the interface is the
// same inert stub test_translation_directory_bounds.cpp uses.
class RecordingPhy : public SSD_Components::NVMPHYONFI
{
public:
	std::map<PPA_type, LPA_type> stamped;

	RecordingPhy() : NVMPHYONFI("n54.phy", kChannels, kChips, kDies, kPlanes) {}

	void ChangeFlashPageStatusForPreconditioning(const PhysicalPageAddress& a,
		const LPA_type lpa) override { stamped[encode(a)] = lpa; }

	static PPA_type encode(const PhysicalPageAddress& a)
	{
		return ((((PPA_type)a.ChannelID * kChips + a.ChipID) * kDies + a.DieID) * kPlanes + a.PlaneID)
			* kBlocks * kPages + (PPA_type)a.BlockID * kPages + a.PageID;
	}

	LPA_type GetMetadata(flash_channel_ID_type, flash_chip_ID_type, flash_die_ID_type,
		flash_plane_ID_type, flash_block_ID_type, flash_page_ID_type) override { return NO_LPA; }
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
	void ChangeMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, const void*) override {}
	void ReadMemoryStatusPreconditioning(const NVM::NVMMemoryAddress*, void*) override {}
	void StartSimulation() override {}
	void ValidateSimulationConfig() override {}
	void ExecuteSimulatorEvent(MQSimEngine::SimEvent*) override {}
};

class AmuProbe : public AddressMappingUnitPageLevel
{
public:
	AmuProbe(SSD_Components::NVMPHYONFI* phy, SSD_Components::FlashBlockManagerBase* bm, bool fdp)
		: AddressMappingUnitPageLevel("n54.amu", /*ftl*/ nullptr, phy, bm,
			/*ideal_mapping_table*/ true, /*cmt_capacity*/ 1024 * 1024,
			Flash_Plane_Allocation_Scheme_Type::CWDP, kStreams,
			kChannels, kChips, kDies, kPlanes,
			assignAll(kChannels), assignAll(kChips), assignAll(kDies), assignAll(kPlanes),
			kBlocks, kPages, kSectorsPerPage, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			kOverprovisioning, fdp, newDeviceStats(), partitionForDevice()) {}
	using AddressMappingUnitPageLevel::domains;
	using AddressMappingUnitPageLevel::onlineCreateEntryForReads;
	LPA_type LogicalPages() { return domains[0]->availableLogicalPageNo; }
	PPA_type Mapped(LPA_type lpa) { return domains[0]->GlobalMappingTable[lpa].PPA; }
};

void run(const std::string& label, SSD_Components::FlashBlockManagerBase& bm, bool fdp)
{
	RecordingPhy phy;
	AmuProbe amu(&phy, &bm, fdp);

	std::vector<LPA_type> lpas;
	for (unsigned int i = 0; i < kReads; i++) {
		const LPA_type lpa = (LPA_type)(i * 7 + 3);   // spread across both planes
		if (lpa >= amu.LogicalPages()) { break; }
		lpas.push_back(lpa);
		NVMTransactionFlashRD* tr = new NVMTransactionFlashRD(
			Transaction_Source_Type::USERIO, 0, kSectorsPerPage * SECTOR_SIZE_IN_BYTE,
			lpa, NO_PPA, PhysicalPageAddress(), nullptr, 0, nullptr, 0, 0);
		amu.onlineCreateEntryForReads(tr);
		delete tr;
	}
	check(lpas.size() >= 50,
		label + ": the fixture created enough unmapped reads to expose aliasing",
		"created " + std::to_string(lpas.size()));

	// 1 + 2.  The live mapping is injective: each live LPA has one PPA, and no two
	//         simultaneously live LPAs name the same valid physical page.
	std::map<PPA_type, unsigned int> live;
	for (LPA_type lpa : lpas) { live[amu.Mapped(lpa)]++; }
	unsigned int shared = 0, worst = 0;
	for (auto& kv : live) {
		if (kv.second > 1) { ++shared; if (kv.second > worst) { worst = kv.second; } }
	}
	check(shared == 0,
		label + ": no two simultaneously live LPAs share one physical page",
		std::to_string(shared) + " pages carry more than one live LPA, worst "
			+ std::to_string(worst));
	check(live.size() == lpas.size(),
		label + ": the live LPA -> PPA mapping is injective",
		std::to_string(lpas.size()) + " live LPAs resolve to only "
			+ std::to_string(live.size()) + " pages");

	// 3.  A user read sent to the page an LPA maps to finds that LPA in its
	//     metadata, so it keeps its own logical identity.
	unsigned int metadata_wrong = 0, metadata_missing = 0;
	for (LPA_type lpa : lpas) {
		auto it = phy.stamped.find(amu.Mapped(lpa));
		if (it == phy.stamped.end()) { ++metadata_missing; }
		else if (it->second != lpa) { ++metadata_wrong; }
	}
	check(metadata_wrong == 0,
		label + ": every mapped page carries its own LPA in metadata, so a user read of "
		"it resolves to the LPA that was asked for",
		std::to_string(metadata_wrong) + " pages are stamped with a different LPA");
	check(metadata_missing == 0,
		label + ": every mapped page was stamped at all",
		std::to_string(metadata_missing) + " mapped pages carry no metadata");

	// 4.  The mapping is stable: looking an LPA up again returns the same page.
	std::vector<PPA_type> first;
	for (LPA_type lpa : lpas) { first.push_back(amu.Mapped(lpa)); }
	bool stable = true;
	for (std::size_t i = 0; i < lpas.size(); i++) {
		if (amu.Mapped(lpas[i]) != first[i]) { stable = false; }
	}
	check(stable, label + ": a second lookup of the same LPA returns the same page");
}

}  // namespace

int main()
{
	std::cout << kTrigger << std::endl;
	std::cout.flush();

	{
		SSD_Components::FlashBlockManagerMultiStream bm(
			nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages);
		run("MultiStream", bm, /*fdp*/ false);
	}
	{
		SSD_Components::FlashBlockManagerFDP bm(
			nullptr, 1000, kStreams, kChannels, kChips, kDies, kPlanes, kBlocks, kPages,
			SSD_Components::RUHIsolationModes::INITIALLY_ISOLATED);
		run("FDP", bm, /*fdp*/ true);
	}

	std::cout << (failures == 0 ? "RESULT: PASS" : "RESULT: FAIL") << std::endl;
	return failures == 0 ? 0 : 1;
}
